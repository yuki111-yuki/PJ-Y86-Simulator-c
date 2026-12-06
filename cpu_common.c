#define _POSIX_C_SOURCE 199309L
#include "cpu_common.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

uint64_t read_mem(CPU *cpu, uint64_t addr, unsigned size)
{
    uint64_t value = 0;
    if (size > MEM_SIZE || addr > MEM_SIZE - size) {
        cpu->stat = ADR;
        return 0;
    }
    for (unsigned i = 0; i < size; i++)
        value |= (uint64_t)cpu->memory[addr + i] << (8 * i);
    return value;
}

void write_mem(CPU *cpu, uint64_t addr, unsigned size, uint64_t value)
{
    if (size > MEM_SIZE || addr > MEM_SIZE - size) {
        cpu->stat = ADR;
        return;
    }
    for (unsigned i = 0; i < size; i++)
        cpu->memory[addr + i] = (uint8_t)(value >> (8 * i));
}

int check_cond(const CPU *cpu, int ifun)
{
    switch (ifun) {
    case 0: return 1;
    case 1: return (cpu->sf ^ cpu->of) || cpu->zf;
    case 2: return cpu->sf ^ cpu->of;
    case 3: return cpu->zf;
    case 4: return !cpu->zf;
    case 5: return !(cpu->sf ^ cpu->of);
    case 6: return !(cpu->sf ^ cpu->of) && !cpu->zf;
    default: return 0;
    }
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/*
 * Portable replacement for POSIX getline(): reads one line from `input` into
 * `*line`, keeping the terminating '\n' when present, and NUL-terminates it.
 * The buffer grows on demand, so lines of any length are supported.
 * Returns 1 when a line was read, 0 at end of file, and -1 when the buffer
 * could not be grown (out of memory).
 */
static int read_line(char **line, size_t *capacity, FILE *input)
{
    size_t length = 0;
    int c;
    while ((c = fgetc(input)) != EOF) {
        if (length + 2 > *capacity) {
            size_t new_capacity = *capacity ? *capacity * 2 : 128;
            char *grown = realloc(*line, new_capacity);
            if (!grown) return -1;
            *line = grown;
            *capacity = new_capacity;
        }
        (*line)[length++] = (char)c;
        if (c == '\n') break;
    }
    if (length == 0 && c == EOF) return 0;
    (*line)[length] = '\0';
    return 1;
}

static int load_program(CPU *cpu, FILE *input)
{
    char *line = NULL;
    size_t capacity = 0, line_number = 0;
    int result = 0, status = 0;
    while ((status = read_line(&line, &capacity, input)) > 0) {
        line_number++;
        char *comment = strchr(line, '|');
        if (comment) *comment = '\0';
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char *address = line;
        while (isspace((unsigned char)*address)) address++;
        char *data = colon + 1;
        while (isspace((unsigned char)*data)) data++;
        if (!*address || !*data) continue;
        char *end;
        errno = 0;
        if (*address == '-') goto invalid;
        uintmax_t addr = strtoumax(address, &end, 16);
        while (isspace((unsigned char)*end)) end++;
        if (errno || end == address || *end) goto invalid;
        while (*data) {
            while (isspace((unsigned char)*data)) data++;
            if (!*data) break;
            int high = hex_digit((unsigned char)data[0]);
            int low = data[1] ? hex_digit((unsigned char)data[1]) : -1;
            if (high < 0 || low < 0) goto invalid;
            if (addr < MEM_SIZE) cpu->memory[addr] = (uint8_t)((high << 4) | low);
            if (addr < UINTMAX_MAX) addr++;
            data += 2;
        }
        continue;
invalid:
        fprintf(stderr, "Invalid .yo input at line %zu\n", line_number);
        result = -1;
        break;
    }
    if (status < 0) {
        fputs("Out of memory reading .yo input\n", stderr);
        result = -1;
    }
    if (ferror(input)) {
        perror("Reading .yo input");
        result = -1;
    }
    free(line);
    return result;
}

static int64_t signed_value(uint64_t value)
{
    if (value <= INT64_MAX) return (int64_t)value;
    return -1 - (int64_t)(UINT64_MAX - value);
}

typedef struct {
    uint64_t from;
    uint64_t to;
    int icode;
    int ifun;
    int taken;
} LiveTransfer;

static LiveTransfer live_transfers[64];
static size_t live_transfer_count;

static const char *register_name(int reg)
{
    static const char *names[] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "RNONE"
    };
    return reg >= 0 && reg <= RNONE ? names[reg] : "?";
}

static const char *instruction_name(int icode, int ifun)
{
    static const char *move_names[] = {"rrmovq", "cmovle", "cmovl", "cmove", "cmovne", "cmovge", "cmovg"};
    static const char *jump_names[] = {"jmp", "jle", "jl", "je", "jne", "jge", "jg"};
    static const char *alu_names[] = {"addq", "subq", "andq", "xorq"};
    switch (icode) {
    case I_HALT: return "halt";
    case I_NOP: return "nop";
    case I_RRMOVQ: return ifun >= 0 && ifun <= 6 ? move_names[ifun] : "cmov?";
    case I_IRMOVQ: return "irmovq";
    case I_RMMOVQ: return "rmmovq";
    case I_MRMOVQ: return "mrmovq";
    case I_ALU: return ifun >= 0 && ifun <= 3 ? alu_names[ifun] : "OP?";
    case I_JMP: return ifun >= 0 && ifun <= 6 ? jump_names[ifun] : "j?";
    case I_CALL: return "call";
    case I_RET: return "ret";
    case I_PUSHQ: return "pushq";
    case I_POPQ: return "popq";
    default: return "invalid";
    }
}

static void sleep_ms(unsigned milliseconds)
{
#ifdef _WIN32
    Sleep(milliseconds);
#else
    struct timespec duration;
    duration.tv_sec = milliseconds / 1000;
    duration.tv_nsec = (long)(milliseconds % 1000) * 1000000L;
    nanosleep(&duration, NULL);
#endif
}

static void enable_live_console(void)
{
    /* Render each full frame in one console write to avoid visible clear-screen flicker. */
    setvbuf(stderr, NULL, _IOFBF, 16384);
#ifdef _WIN32
    HANDLE output = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode;
    if (GetConsoleMode(output, &mode))
        SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    SetConsoleTitleA("Y86-64 // Live Execution");
    CONSOLE_FONT_INFOEX font = {0};
    font.cbSize = sizeof(font);
    if (GetCurrentConsoleFontEx(output, FALSE, &font)) {
        font.dwFontSize.X = 12;
        font.dwFontSize.Y = 20;
        font.FontWeight = FW_NORMAL;
        lstrcpynW(font.FaceName, L"Consolas", LF_FACESIZE);
        SetCurrentConsoleFontEx(output, FALSE, &font);
    }
    HWND window = GetConsoleWindow();
    if (window) ShowWindow(window, SW_MAXIMIZE);
#endif
}

static void format_instruction(const CPU *cpu, char *buffer, size_t size)
{
    const char *name = instruction_name(cpu->icode, cpu->ifun);
    switch (cpu->icode) {
    case I_RRMOVQ:
        snprintf(buffer, size, "%s %%%s, %%%s", name, register_name(cpu->rA), register_name(cpu->rB));
        break;
    case I_IRMOVQ:
        snprintf(buffer, size, "irmovq 0x%" PRIx64 ", %%%s", cpu->valC, register_name(cpu->rB));
        break;
    case I_RMMOVQ:
        snprintf(buffer, size, "%s %%%s, 0x%" PRIx64 "(%%%s)", name,
                 register_name(cpu->rA), cpu->valC, register_name(cpu->rB));
        break;
    case I_MRMOVQ:
        snprintf(buffer, size, "mrmovq 0x%" PRIx64 "(%%%s), %%%s",
                 cpu->valC, register_name(cpu->rB), register_name(cpu->rA));
        break;
    case I_ALU:
        snprintf(buffer, size, "%s %%%s, %%%s", name, register_name(cpu->rA), register_name(cpu->rB));
        break;
    case I_JMP:
    case I_CALL:
        snprintf(buffer, size, "%s 0x%03" PRIx64, name, cpu->valC);
        break;
    case I_PUSHQ:
    case I_POPQ:
        snprintf(buffer, size, "%s %%%s", name, register_name(cpu->rA));
        break;
    default:
        snprintf(buffer, size, "%s", name);
        break;
    }
}

static void record_live_transfer(uint64_t from, const CPU *cpu)
{
    if (cpu->icode != I_CALL && cpu->icode != I_RET && cpu->icode != I_JMP) return;
    if (live_transfer_count >= sizeof(live_transfers) / sizeof(live_transfers[0])) return;
    LiveTransfer *event = &live_transfers[live_transfer_count++];
    event->from = from;
    event->to = cpu->pc;
    event->icode = cpu->icode;
    event->ifun = cpu->ifun;
    event->taken = cpu->icode != I_JMP || cpu->cnd;
}

static void render_live_frame(const CPU *cpu, uint64_t from, unsigned step, int stage)
{
    static const char *stages[] = {"FETCH", "DECODE", "EXECUTE", "MEMORY", "WRITE BACK", "PC UPDATE"};
    static const char *stage_colors[] = {
        "\x1b[38;2;73;205;242m", "\x1b[38;2;158;133;255m", "\x1b[38;2;255;190;78m",
        "\x1b[38;2;35;205;174m", "\x1b[38;2;107;216;137m", "\x1b[38;2;255;121;121m"
    };
    const char *reset = "\x1b[0m";
    const char *bright = "\x1b[38;2;242;247;255m";
    const char *muted = "\x1b[38;2;129;148;173m";
    const char *cyan = "\x1b[38;2;78;221;230m";
    const char *amber = "\x1b[38;2;255;190;78m";
    char instruction[96];
    format_instruction(cpu, instruction, sizeof(instruction));

    fprintf(stderr, "\x1b[2J\x1b[H\x1b[48;2;8;14;26m");
    fprintf(stderr, "%sY86-64%s   /   %sLIVE EXECUTION%s   %sabs-asum-jmp.yo%s\n",
            cyan, reset, bright, reset, muted, reset);
    fprintf(stderr, "%sSUM OF ABSOLUTES%s   four 64-bit values at 0x018 -> %sRAX%s\n",
            cyan, reset, bright, reset);
    fprintf(stderr, "%sRUN%s   cpu.exe --live < abs-asum-jmp.yo\n", muted, reset);

    fprintf(stderr, "%sSTEP %02u%s   %sPC 0x%03" PRIx64 "%s\n",
            amber, step, reset, bright, from, reset);
    fprintf(stderr, "%s%s%s\n", bright, instruction, reset);

    for (int i = 0; i < 6; i++) {
        const char *color = i == stage ? stage_colors[i] : (i < stage ? cyan : muted);
        fprintf(stderr, "%s%s%s%s%s", color, i == stage ? "[ " : "  ", stages[i], i == stage ? " ]" : "", reset);
        if (i == 2) fprintf(stderr, "\n");
        else if (i < 5) fprintf(stderr, "  %s>%s  ", muted, reset);
    }
    fprintf(stderr, "\n");

    if (stage >= 1) {
        fprintf(stderr, "%sOPERANDS%s   valA %" PRId64 "\n", cyan, reset, signed_value(cpu->valA));
        fprintf(stderr, "           valB %" PRId64 "   valC 0x%" PRIx64 "\n",
                signed_value(cpu->valB), cpu->valC);
    }
    if (stage >= 2)
        fprintf(stderr, "%sEXECUTE%s    valE %" PRId64 "    cnd %d    ZF %d   SF %d   OF %d\n",
                stage_colors[2], reset, signed_value(cpu->valE), cpu->cnd, cpu->zf, cpu->sf, cpu->of);
    if (stage >= 3)
        fprintf(stderr, "%sMEMORY%s     valM %" PRId64 "\n", stage_colors[3], reset, signed_value(cpu->valM));
    if (stage >= 5)
        fprintf(stderr, "%sNEXT PC%s    0x%03" PRIx64 "\n", stage_colors[5], reset, cpu->pc);

    fprintf(stderr, "%sARCHITECTURAL STATE%s\n", muted, reset);
    fprintf(stderr, "RAX  %" PRId64 "\n", signed_value(cpu->reg[RAX]));
    fprintf(stderr, "RDI  0x%03" PRIx64 "   RSI %" PRId64 "   RSP 0x%03" PRIx64 "\n",
            cpu->reg[RDI], signed_value(cpu->reg[RSI]), cpu->reg[RSP]);
    fprintf(stderr, "R10  %" PRId64 "   R11 %" PRId64 "   CC ZF=%d SF=%d OF=%d\n",
            signed_value(cpu->reg[R10]), signed_value(cpu->reg[R11]), cpu->zf, cpu->sf, cpu->of);
    fprintf(stderr, "%sCALL -> LOOP (JNE) -> SIGN TEST (JLE) -> RET -> HALT%s\n",
            amber, reset);
    if (cpu->stat == HLT)
        fprintf(stderr, "\n%sHALT%s   STAT=HLT   PC=0x%03" PRIx64 "   RAX=%" PRId64 "\n",
                stage_colors[4], reset, cpu->pc, signed_value(cpu->reg[RAX]));
    fflush(stderr);
}

static uint64_t live_word_at(const CPU *cpu, unsigned address)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; i++)
        value |= (uint64_t)cpu->memory[address + i] << (8 * i);
    return value;
}

static void render_live_ready(const CPU *cpu)
{
    const char *reset = "\x1b[0m";
    const char *white = "\x1b[38;2;242;247;255m";
    const char *cyan = "\x1b[38;2;78;221;230m";
    const char *muted = "\x1b[38;2;129;148;173m";
    fprintf(stderr, "\x1b[2J\x1b[H\x1b[48;2;8;14;26m");
    fprintf(stderr, "%sY86-64%s   /   %sLIVE EXECUTION%s\n", cyan, reset, white, reset);
    fprintf(stderr, "%sabs-asum-jmp.yo%s   four 64-bit values -> sum of absolutes in RAX\n", white, reset);
    fprintf(stderr, "%sINPUT%s   [0x018] %" PRId64 "   [0x020] %" PRId64 "\n",
            cyan, reset, signed_value(live_word_at(cpu, 0x018)), signed_value(live_word_at(cpu, 0x020)));
    fprintf(stderr, "       [0x028] %" PRId64 "   [0x030] %" PRId64 "\n",
            signed_value(live_word_at(cpu, 0x028)), signed_value(live_word_at(cpu, 0x030)));
    fprintf(stderr, "%sRUN%s   cpu.exe --live < abs-asum-jmp.yo\n", muted, reset);
    fprintf(stderr, "%sPC 0x%03" PRIx64 "   ·   STAT AOK%s\n", cyan, cpu->pc, reset);
    fflush(stderr);
}

static void render_live_summary(const CPU *cpu, unsigned steps)
{
    const char *reset = "\x1b[0m";
    const char *white = "\x1b[38;2;242;247;255m";
    const char *cyan = "\x1b[38;2;78;221;230m";
    const char *amber = "\x1b[38;2;255;190;78m";
    const char *violet = "\x1b[38;2;158;133;255m";
    const char *green = "\x1b[38;2;107;216;137m";
    fprintf(stderr, "\x1b[2J\x1b[H\x1b[48;2;8;14;26m");
    fprintf(stderr, "%sY86-64%s   /   %sRUN COMPLETE%s\n\n", cyan, reset, white, reset);
    fprintf(stderr, "%sabs-asum-jmp.yo%s   %u instructions   %sSTAT=HLT%s\n\n",
            white, reset, steps, green, reset);
    fprintf(stderr, "%sRAX%s     %s%" PRId64 "%s\n", cyan, reset, white, signed_value(cpu->reg[RAX]), reset);
    fprintf(stderr, "%sPC%s      0x%03" PRIx64 "\n", cyan, reset, cpu->pc);
    fprintf(stderr, "%sRSP%s     0x%03" PRIx64 "\n\n", cyan, reset, cpu->reg[RSP]);
    fprintf(stderr, "%sCONTROL FLOW%s\n", white, reset);

    for (size_t i = 0; i < live_transfer_count; i++) {
        int first = 1;
        for (size_t j = 0; j < i; j++)
            if (live_transfers[j].from == live_transfers[i].from &&
                live_transfers[j].to == live_transfers[i].to &&
                live_transfers[j].icode == live_transfers[i].icode &&
                live_transfers[j].ifun == live_transfers[i].ifun &&
                live_transfers[j].taken == live_transfers[i].taken) first = 0;
        if (!first) continue;
        unsigned count = 0;
        for (size_t j = i; j < live_transfer_count; j++)
            if (live_transfers[j].from == live_transfers[i].from &&
                live_transfers[j].to == live_transfers[i].to &&
                live_transfers[j].icode == live_transfers[i].icode &&
                live_transfers[j].ifun == live_transfers[i].ifun &&
                live_transfers[j].taken == live_transfers[i].taken) count++;
        const char *color = live_transfers[i].icode == I_JMP ? (live_transfers[i].taken ? violet : amber) : cyan;
        fprintf(stderr, "%s%-8s%s  0x%03" PRIx64 "  ->  0x%03" PRIx64,
                color, instruction_name(live_transfers[i].icode, live_transfers[i].ifun), reset,
                live_transfers[i].from, live_transfers[i].to);
        if (live_transfers[i].icode == I_JMP)
            fprintf(stderr, "   %s", live_transfers[i].taken ? "taken" : "fall-through");
        if (count > 1) fprintf(stderr, "   x%u", count);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "\n%sFour values -> absolute sum in RAX%s\n", green, reset);
    fflush(stderr);
}

static void dump_state(const CPU *cpu)
{
    static const char *names[] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14"
    };
    printf("{\"CC\":{\"ZF\":%d,\"SF\":%d,\"OF\":%d},\"MEM\":{",
           cpu->zf, cpu->sf, cpu->of);
    int first = 1;
    for (unsigned addr = 0; addr < MEM_SIZE; addr += 8) {
        uint64_t value = 0;
        for (unsigned i = 0; i < 8; i++)
            value |= (uint64_t)cpu->memory[addr + i] << (8 * i);
        if (value) {
            printf("%s\"%u\":%" PRId64, first ? "" : ",", addr, signed_value(value));
            first = 0;
        }
    }
    printf("},\"PC\":%" PRIu64 ",\"REG\":{", cpu->pc);
    for (unsigned i = 0; i < 15; i++)
        printf("%s\"%s\":%" PRId64, i ? "," : "", names[i], signed_value(cpu->reg[i]));
    printf("},\"STAT\":%d}", cpu->stat);
}

int main(int argc, char **argv)
{
    int live_mode = argc == 2 && strcmp(argv[1], "--live") == 0;
    if (argc > 1 && !live_mode) {
        fputs("Usage: cpu.exe [--live] < program.yo\n", stderr);
        return 2;
    }
    if (live_mode) enable_live_console();

    CPU cpu = {0};
    cpu.stat = AOK;
    cpu.zf = 1;
    cpu.icode = I_NOP;
    cpu.rA = cpu.rB = RNONE;
    if (load_program(&cpu, stdin) != 0) return 1;
    puts("[");
    int first = 1;
    unsigned steps = 0;
    if (live_mode) {
        render_live_ready(&cpu);
        sleep_ms(2500);
    }
    while (cpu.stat == AOK) {
        uint64_t instruction_pc = cpu.pc;
        fetch(&cpu);
        steps++;
        if (live_mode) {
            render_live_frame(&cpu, instruction_pc, steps, 0);
            sleep_ms(200);
        }
        if (cpu.stat == AOK) {
            decode(&cpu);
            if (live_mode) { render_live_frame(&cpu, instruction_pc, steps, 1); sleep_ms(200); }
            execute(&cpu);
            if (live_mode) { render_live_frame(&cpu, instruction_pc, steps, 2); sleep_ms(200); }
            memory_stage(&cpu);
            if (live_mode) { render_live_frame(&cpu, instruction_pc, steps, 3); sleep_ms(200); }
            write_back(&cpu);
            if (live_mode) { render_live_frame(&cpu, instruction_pc, steps, 4); sleep_ms(200); }
            if (cpu.stat == AOK) update_pc(&cpu);
            if (live_mode && (cpu.icode == I_CALL || cpu.icode == I_RET || cpu.icode == I_JMP))
                record_live_transfer(instruction_pc, &cpu);
            if (live_mode) { render_live_frame(&cpu, instruction_pc, steps, 5); sleep_ms(200); }
        } else if (live_mode) {
            render_live_frame(&cpu, instruction_pc, steps, 5);
        }
        if (!first) puts(",");
        dump_state(&cpu);
        if (live_mode) fflush(stdout);
        first = 0;
    }
    puts("\n]");
    if (live_mode) {
        render_live_summary(&cpu, steps);
        sleep_ms(12000);
        fputs("\x1b[0m\x1b[?25h", stderr);
    }
    return ferror(stdout) ? 1 : 0;
}
