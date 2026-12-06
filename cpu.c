#include "cpu_common.h"

static int valid_ifun(int icode, int ifun)
{
    switch (icode) {
    case I_HALT:
    case I_NOP:
    case I_IRMOVQ:
    case I_RMMOVQ:
    case I_MRMOVQ:
    case I_CALL:
    case I_RET:
    case I_PUSHQ:
    case I_POPQ:
        return ifun == 0;
    case I_RRMOVQ:
    case I_JMP:
        return ifun >= 0 && ifun <= 6;
    case I_ALU:
        return ifun >= 0 && ifun <= 3;
    default:
        return 0;
    }
}

static int has_regbyte(int icode)
{
    return icode == I_RRMOVQ || icode == I_IRMOVQ ||
           icode == I_RMMOVQ || icode == I_MRMOVQ ||
           icode == I_ALU || icode == I_PUSHQ || icode == I_POPQ;
}

static int has_constant(int icode)
{
    return icode == I_IRMOVQ || icode == I_RMMOVQ ||
           icode == I_MRMOVQ || icode == I_JMP || icode == I_CALL;
}

static int valid_regbyte(int icode, int rA, int rB)
{
    switch (icode) {
    case I_RRMOVQ:
    case I_RMMOVQ:
    case I_MRMOVQ:
    case I_ALU:
        return rA < RNONE && rB < RNONE;
    case I_IRMOVQ:
        return rA == RNONE && rB < RNONE;
    case I_PUSHQ:
    case I_POPQ:
        return rA < RNONE && rB == RNONE;
    default:
        return 0;
    }
}

void fetch(CPU *cpu)
{
    uint64_t byte0 = read_mem(cpu, cpu->pc, 1);
    if (cpu->stat != AOK) return;

    cpu->icode = (int)(byte0 >> 4);
    cpu->ifun = (int)(byte0 & 15);
    cpu->rA = cpu->rB = RNONE;
    cpu->valC = 0;
    cpu->valP = cpu->pc + 1;

    if (!valid_ifun(cpu->icode, cpu->ifun)) {
        cpu->stat = INS;
        return;
    }
    if (cpu->icode == I_HALT) {
        cpu->stat = HLT;
        return;
    }

    uint64_t cursor = cpu->pc + 1;
    if (has_regbyte(cpu->icode)) {
        uint64_t regbyte = read_mem(cpu, cursor++, 1);
        if (cpu->stat != AOK) return;
        cpu->rA = (int)(regbyte >> 4);
        cpu->rB = (int)(regbyte & 15);
        if (!valid_regbyte(cpu->icode, cpu->rA, cpu->rB)) {
            cpu->stat = INS;
            return;
        }
    }
    if (has_constant(cpu->icode)) {
        cpu->valC = read_mem(cpu, cursor, 8);
        if (cpu->stat != AOK) return;
        cursor += 8;
    }
    cpu->valP = cursor;
}

void decode(CPU *cpu)
{
    int srcA = RNONE, srcB = RNONE;
    switch (cpu->icode) {
    case I_RRMOVQ:
    case I_RMMOVQ:
    case I_ALU:
    case I_PUSHQ:
        srcA = cpu->rA;
        break;
    default:
        break;
    }
    if (cpu->icode == I_RMMOVQ || cpu->icode == I_MRMOVQ ||
        cpu->icode == I_ALU)
        srcB = cpu->rB;
    if (cpu->icode == I_POPQ || cpu->icode == I_RET)
        srcA = srcB = RSP;
    if (cpu->icode == I_PUSHQ || cpu->icode == I_CALL)
        srcB = RSP;

    cpu->valA = srcA == RNONE ? 0 : cpu->reg[srcA];
    cpu->valB = srcB == RNONE ? 0 : cpu->reg[srcB];
}

void execute(CPU *cpu)
{
    uint64_t a, b, result;
    cpu->valE = 0;
    cpu->cnd = 0;

    switch (cpu->icode) {
    case I_RRMOVQ:
        cpu->cnd = check_cond(cpu, cpu->ifun);
        cpu->valE = cpu->valA;
        break;
    case I_IRMOVQ:
        cpu->valE = cpu->valC;
        break;
    case I_RMMOVQ:
    case I_MRMOVQ:
        cpu->valE = cpu->valB + cpu->valC;
        break;
    case I_ALU:
        a = cpu->valA;
        b = cpu->valB;
        switch (cpu->ifun) {
        case 0:
            result = b + a;
            cpu->of = (int)((~(a ^ b) & (result ^ b)) >> 63);
            break;
        case 1:
            result = b - a;
            cpu->of = (int)(((b ^ a) & (b ^ result)) >> 63);
            break;
        case 2:
            result = b & a;
            cpu->of = 0;
            break;
        default:
            result = b ^ a;
            cpu->of = 0;
            break;
        }
        cpu->valE = result;
        cpu->zf = result == 0;
        cpu->sf = (int)(result >> 63);
        break;
    case I_JMP:
        cpu->cnd = check_cond(cpu, cpu->ifun);
        break;
    case I_CALL:
    case I_PUSHQ:
        cpu->valE = cpu->valB - 8;
        break;
    case I_RET:
    case I_POPQ:
        cpu->valE = cpu->valB + 8;
        break;
    default:
        break;
    }
}

void memory_stage(CPU *cpu)
{
    cpu->valM = 0;
    switch (cpu->icode) {
    case I_RMMOVQ:
    case I_PUSHQ:
        write_mem(cpu, cpu->valE, 8, cpu->valA);
        break;
    case I_MRMOVQ:
        cpu->valM = read_mem(cpu, cpu->valE, 8);
        break;
    case I_POPQ:
    case I_RET:
        cpu->valM = read_mem(cpu, cpu->valA, 8);
        break;
    case I_CALL:
        write_mem(cpu, cpu->valE, 8, cpu->valP);
        break;
    default:
        break;
    }
}

void write_back(CPU *cpu)
{
    int dstE = RNONE, dstM = RNONE;
    switch (cpu->icode) {
    case I_RRMOVQ:
        if (cpu->cnd) dstE = cpu->rB;
        break;
    case I_IRMOVQ:
    case I_ALU:
        dstE = cpu->rB;
        break;
    case I_MRMOVQ:
        dstM = cpu->rA;
        break;
    case I_CALL:
    case I_RET:
    case I_PUSHQ:
        dstE = RSP;
        break;
    case I_POPQ:
        dstE = RSP;
        dstM = cpu->rA;
        break;
    default:
        break;
    }

    if (dstE != RNONE) cpu->reg[dstE] = cpu->valE;
    if (dstM != RNONE) cpu->reg[dstM] = cpu->valM;
}

void update_pc(CPU *cpu)
{
    if (cpu->icode == I_CALL || (cpu->icode == I_JMP && cpu->cnd))
        cpu->pc = cpu->valC;
    else if (cpu->icode == I_RET)
        cpu->pc = cpu->valM;
    else
        cpu->pc = cpu->valP;
}
