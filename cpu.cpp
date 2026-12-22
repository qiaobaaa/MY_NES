#include <stdio.h>
#include "cpu.h"
#include "bus.h"
#include "apu.h"   /* 只需 apu.irq_flag：APU 这一路 IRQ 源的电平，见 cpu_run 的 IRQ 检查 */
int64_t cpu_cycles;
static Instruction opcode_table[256];

/* 用于获得 CPU 状态寄存器中的指定状态, 具体内容见后面的注释 */
#define FLAG_CARRY 0x01
#define FLAG_ZERO 0x02
#define FLAG_INTERRUPT 0x04
#define FLAG_DECIMAL 0x08
#define FLAG_BREAK 0x10
#define FLAG_UNUSED 0x20
#define FLAG_OVERFLOW 0x40
#define FLAG_NEGATIVE 0x80

static uint8_t cur_opcode;      // cpu_run 取指后填入
static uint8_t illegal_last = 0x00;

/* CPU 寄存器
 * 各个寄存器的名称已经在程序中给出
 * 状态寄存器 p 中各个位的作用:
 *    7  bit  0
 *    ---- ----
 *    NVsB DIZC
 *    |||| ||||
 *    |||| |||+- Carry: 进位标志. 加法有进位或减法**无**借位时置 1
 *    |||| ||+-- Zero: 零标志. 运算结果为 0 时, 该位置 1
 *    |||| |+--- Interrupt: 中断屏蔽标志. 为 0 的时候允许 IRQ 和 NMI, 为 1 的时候只允许 NMI
 *    |||| +---- Decimal:  十进制标志置 1 后, ADC 和 SBC 指令使用十进制表示 (在 NES 中未被使用)
 *    ||++------ B: 用于表示软件中断的状态等, 具体参考此处. http://wiki.nesdev.com/w/index.php/CPU_status_flag_behavior
 *    |+-------- Overflow: 溢出标志. 有溢出时为 1, 无溢出时为 0
 *    +--------- Negative: 负数标志. 无溢出时 1 表示结果为负, 有溢出是 1 表示结果为正
 */

/* 
struct _cpu {
    uint8_t  a;    // 累加寄存器 Accumulator
    uint8_t  x;    // 变址寄存器 Index Register X
    uint8_t  y;    // 变址寄存器 Index Register Y
    uint8_t  sp;   // 堆栈指针   Stack Pointer
    uint8_t  p;    // 状态寄存器 Status Register
    uint16_t pc;   // 程序计数器 Program Counter
} cpu;
*/

/* 显示 CPU 寄存器, 时钟等信息 */
void cpu_debugger() {
  printf("CPU REGISTERS:\n");
  printf("A:   %x\n", cpu.a);
  printf("X:   %x\n", cpu.x);
  printf("Y:   %x\n", cpu.y);
  printf("SP:  %x\n", cpu.sp);
  printf("P:   %x\n", cpu.p);
  printf("PC:  %x\n", cpu.pc);
  printf("\n");
  printf("CPU CLOCK: %llu\n\n", cpu_clock());
}

/* 初始化 CPU */
void cpu_init() {
  // http://wiki.nesdev.com/w/index.php/CPU_power_up_state
  cpu_cycles = 0;
  uint16_t i;
  cpu.a = 0;
  cpu.x = 0;
  cpu.y = 0;
  //cpu.p = 0x24;
  cpu.p = 0x34; // `（`cpu.cpp:65`）：真机上电是 `0x34`（B 位也是 1）。只在第一条 `PHP/BRK` 之前有影响。
  cpu.sp = 0xfd;
  memory_write_byte(0x4017, 0);  // frame irq enabled
  memory_write_byte(0x4015, 0);  // all channels disabled
  /*
  for (i = 0x4017; i <= 0x400f; i++) {
    memory_write_byte(i, 0);
  }
  */
  for (i = 0x4000; i <= 0x4017; i++) {
  if (i == 0x4014) continue;   // 写 $4014 会触发 sprite DMA
  memory_write_byte(i, 0);
}

  cpu.pc = memory_read_word(0xfffc);
  cpu_init_table();
  cpu.irq_nmi = 0;
  cpu.irq_nmi_delay = 0;
  cpu.irq_pending = 0;
  cpu.write_burst = 0;
}

/* CPU 复位 */
void cpu_reset() {
  cpu.sp -= 3;
  cpu.p |= FLAG_INTERRUPT;
  memory_write_byte(0x4015, 0);  // APU was silenced
  cpu.pc = memory_read_word(0xfffc);
}
/*
static inline void cpu_checknz(uint8_t n)
{
    if((n >> 7) & 1) { cpu.p |= FLAG_NEGATIVE; } else { cpu.p &= ~FLAG_NEGATIVE; }
    if(n == 0)       { cpu.p |= FLAG_ZERO; }     else { cpu.p &= ~FLAG_ZERO; }
}

static inline void cpu_modify_flag(uint8_t flag, int value) {
    if(value) { cpu.p |= flag; }
    else      { cpu.p &= ~flag; }
}
*/
static inline __attribute__((always_inline)) void cpu_checknz(uint8_t n) {
  // 1. Negative Flag:
  // 直接提取 n 的第 7 位，并将其与 FLAG_NEGATIVE 的掩码对齐。
  // 如果 FLAG_NEGATIVE 本身就是 0x80，那么 (n & FLAG_NEGATIVE) 就足够了。
  // 如果 FLAG_NEGATIVE 是其他位，则需要：((n >> 7) & 1) * FLAG_NEGATIVE
  cpu.p = (cpu.p & ~FLAG_NEGATIVE) | (n & FLAG_NEGATIVE);

  // 2. Zero Flag:
  // 使用 !n。在 C++ 中，!n 的结果是布尔值 (true/1 或 false/0)。
  // 强制转为 uint8_t 后，再乘以 flag，实现“有则加，无则零”的效果。
  cpu.p = (cpu.p & ~FLAG_ZERO) | ((uint8_t)!n * FLAG_ZERO);
}

static inline __attribute__((always_inline)) void cpu_modify_flag(uint8_t flag, int value) {
  // 优化：利用 !!value 将任何非零值统一转为 1，再转为 0
  // 这样就完全去掉了 if/else 判断
  cpu.p = (cpu.p & ~flag) | ((uint8_t) !!value * flag);
}


/* 检查并设置 Zero Flag 与 Negative Flag */
/*
static inline void cpu_checknz(uint8_t n)
{
    if((n >> 7) & 1) { cpu.p |= FLAG_NEGATIVE; } else { cpu.p &= ~FLAG_NEGATIVE; }
    if(n == 0)       { cpu.p |= FLAG_ZERO; }     else { cpu.p &= ~FLAG_ZERO; }
}
*/
/* 检查并设置 Zero Flag 与 Negative Flag */

/*
static inline __attribute__((always_inline)) void cpu_checknz(uint8_t n) {
    // 优化：消除 if/else  
    // Negative Flag: 检查 bit 7  
    cpu.p = (cpu.p & ~FLAG_NEGATIVE) | ((n & 0x80) ? FLAG_NEGATIVE : 0);
    // Zero Flag: n == 0 ? 1 : 0  
    cpu.p = (cpu.p & ~FLAG_ZERO) | ((n == 0) ? FLAG_ZERO : 0);
}
static inline __attribute__((always_inline)) void cpu_modify_flag(uint8_t flag, int value) {
    // 优化：消除 if/else，使用掩码直接操作  
    // value 为 1 则设置，为 0 则清除  
    cpu.p = (cpu.p & ~flag) | (value ? flag : 0);
}
*/
/*
static inline void cpu_checknz(uint8_t n) {
    // 优化：消除 if/else  
    // Negative Flag: 检查 bit 7  
    cpu.p = (cpu.p & ~FLAG_NEGATIVE) | ((n & 0x80) ? FLAG_NEGATIVE : 0);
    // Zero Flag: n == 0 ? 1 : 0  
    cpu.p = (cpu.p & ~FLAG_ZERO) | ((n == 0) ? FLAG_ZERO : 0);
}

static inline  void cpu_modify_flag(uint8_t flag, int value) {
    // 优化：消除 if/else，使用掩码直接操作  
    // value 为 1 则设置，为 0 则清除  
    cpu.p = (cpu.p & ~flag) | (value ? flag : 0);
}
*/
//注：在 ESP32-P4 (RISC-V 架构) 上，条件分支（Branch）的代价较高，尽量使用位掩码。
//虽然去掉了 if/else 块，但 ? : 三元运算符在某些编译器环境下依然会生成条件分支指令（Branch）。为了绝对的“无分支（Branchless）”，你可以尝试：
/*
static inline void cpu_checknz(uint8_t n) {
    // 使用位运算直接计算，完全避免三元运算符或分支  
    uint8_t nz = 0;
    nz |= (n & 0x80) ? FLAG_NEGATIVE : 0;
    nz |= (n == 0) ? FLAG_ZERO : 0;
    cpu.p = (cpu.p & ~(FLAG_NEGATIVE | FLAG_ZERO)) | nz;
}
*/
/*
static inline void cpu_checknz(uint8_t n) {
    // n & 0x80 得到 0x80 或 0，直接按位或进去  
    // (n == 0) 得到 1 或 0，左移 1 位得到 FLAG_ZERO (0x02) 或 0  
    uint8_t nz = (n & 0x80) | ((n == 0) << 1);
    cpu.p = (cpu.p & ~(FLAG_NEGATIVE | FLAG_ZERO)) | nz;
}
*/
//注：这样写完全消除了三元运算符，强制编译器使用逻辑指令而非跳转指令。

/* 修改 Flags */

/*
static inline  void cpu_modify_flag(uint8_t flag, int value) {
    // 优化：消除 if/else，使用掩码直接操作  
    // value 为 1 则设置，为 0 则清除  
    cpu.p = (cpu.p & ~flag) | (value ? flag : 0);
}
*/
/*
static inline void cpu_modify_flag(uint8_t flag, int value) {
    // value 为 1 时，-value 为 0xFFFFFFFF (全1)  
    // value 为 0 时，-value 为 0x00000000 (全0)  
    // 这样可以完全去掉三元运算符  
    cpu.p = (cpu.p & ~flag) | (flag & -(uint8_t)value);
}
*/
/* 栈操作 */
/*
static inline void cpu_stack_push_byte(uint8_t data) { memory_write_byte(0x100 + cpu.sp, data); cpu.sp -= 1; }
static inline void cpu_stack_push_word(uint16_t data) { memory_write_word(0x0ff + cpu.sp, data); cpu.sp -= 2; }
static inline uint8_t  cpu_stack_pop_byte() { cpu.sp += 1; return memory_read_byte(0x100 + cpu.sp); }
static inline uint16_t cpu_stack_pop_word() { cpu.sp += 2; return memory_read_word(0x0ff + cpu.sp); }
*/
static inline void cpu_stack_push_byte(uint8_t data) {
  memory_write_byte(0x100 + cpu.sp, data);
  cpu.sp--;
}

static inline void cpu_stack_push_word(uint16_t data) {
  cpu_stack_push_byte((data >> 8) & 0xFF);  // 高字节先
  cpu_stack_push_byte(data & 0xFF);         // 低字节后
}

static inline uint8_t cpu_stack_pop_byte(void) {
  cpu.sp++;
  return memory_read_byte(0x100 + cpu.sp);
}

static inline uint16_t cpu_stack_pop_word(void) {
  uint8_t low = cpu_stack_pop_byte();
  uint8_t high = cpu_stack_pop_byte();
  return (uint16_t)((high << 8) | low);
}


/* 存储 CPU 经过寻址后得到的地址和该地址对应的值 */
uint16_t op_address;
uint8_t op_value;
uint8_t additional_cycles;  // 对于某些寻址方式, 如果跨页访问, 需要多使用一个 CPU Cycle

static inline void cpu_rmw_store(uint8_t orig, uint8_t now) {
  //if (op_address & 0x8000) memory_write_byte(op_address, orig);  // burst==1，生效
  //if (!(op_address & 0x8000)) memory_write_byte(op_address, orig);
  memory_write_byte(op_address, orig);   // 第 1 次：旧值
  memory_write_byte(op_address, now);                            // burst==2，MMC1 丢弃
}

// ③ RMW 六条需要一个"会读但不加惩罚"的寻址
static inline void cpu_addressing_absolute_x_rmw() {
  uint16_t base = memory_read_word(cpu.pc);
  op_address = base + cpu.x;
  op_value = memory_read_byte(op_address);  // RMW 要读原值
  cpu.pc += 2;
  additional_cycles = 0;  // RMW abs,X 恒 7
}

/* implied (1 字节)
 * 隐含寻址. 与累加器寻址类似, 不过指令所需的操作数不在 A 中, 而在其他寄存器中
 */
static inline void cpu_addressing_implied() {
  additional_cycles = 0;
}

/* accumulator (1 字节)
 * 缩写: A
 * 累加器寻址. 指令所需操作数在累加器 A 中, 无需操作数
 */
static inline void cpu_addressing_accumulator() {
  additional_cycles = 0;
}

/* immediate (2 字节)
 * 缩写: #v
 * 立即数寻址. 后面跟一个 8 位的立即数
 */
static inline void cpu_addressing_immediate() {
  op_value = memory_read_byte(cpu.pc);
  cpu.pc++;
  additional_cycles = 0;
}

/* zeropage (2 字节)
 * 缩写: d
 * 零页寻址. 地址 00 ~ FF 为零页地址
 */
static inline void cpu_addressing_zeropage() {
  op_address = memory_read_byte(cpu.pc);
  op_value = memory_read_byte(op_address);
  cpu.pc++;
  additional_cycles = 0;
}

/* zeropage, X-indexed (2 字节)
 * 缩写: d,x
 * 使用寄存器 X 的零页寻址. 在零页寻址的基础上, 地址与 X 中的值相加
 */
static inline void cpu_addressing_zeropage_x() {
  op_address = (memory_read_byte(cpu.pc) + cpu.x) & 0xff;
  op_value = memory_read_byte(op_address);
  cpu.pc++;
  additional_cycles = 0;
}

/* zeropage, Y-indexed (2 字节)
 * 缩写: d,y
 * 使用寄存器 Y 的零页寻址. 在零页寻址的基础上, 地址与 Y 中的值相加
 */
static inline void cpu_addressing_zeropage_y() {
  op_address = (memory_read_byte(cpu.pc) + cpu.y) & 0xff;
  op_value = memory_read_byte(op_address);
  cpu.pc++;
  additional_cycles = 0;
}

/* absolute (3 字节)
 * 缩写: a
 * 直接寻址. 操作数即为内存地址, 低位在前, 高位在后
 */
static inline void cpu_addressing_absolute() {
  op_address = memory_read_word(cpu.pc);
  op_value = memory_read_byte(op_address);
  cpu.pc += 2;
  additional_cycles = 0;
}

/* absolute (3 字节) —— 跳转专用：只取操作数，不去读目标地址的内容
 * 真机 JMP/JSR 的时序里没有"读目标地址"这一步。
 * 若共用 cpu_addressing_absolute()，会多一次 memory_read_byte(op_address)：
 *   目标 $2007 → VRAM 地址计数器 +1（后续写画会整体偏移）
 *   目标 $4015 → 清掉 APU 帧中断标志（音乐/IRQ 时序异常）
 *   目标 $2002 → 清掉 vblank 标志
 */
static inline void cpu_addressing_absolute_jump() {
  op_address = memory_read_word(cpu.pc);
  cpu.pc += 2;
  additional_cycles = 0;
}

/* absolute, X-indexed (3 字节)
 * 缩写: a,x
 * 使用寄存器 X 的直接变址寻址. 16 位地址做为基地址, 与寄存器 X 的内容相加
 */
/*
static inline void cpu_addressing_absolute_x() {
    op_address = memory_read_word(cpu.pc) + cpu.x;
    op_value = memory_read_byte(op_address);
    cpu.pc += 2;
    if ((op_address >> 8) != (cpu.pc >> 8)) {
        additional_cycles = 1;
    }
    else {
        additional_cycles = 0;
    }
}
*/
//修改版使用base
static inline void cpu_addressing_absolute_x() {
  uint16_t base = memory_read_word(cpu.pc);  // 新增：保存 base
  op_address = base + cpu.x;                 // 改：用 base
  op_value = memory_read_byte(op_address);
  cpu.pc += 2;
  if ((op_address >> 8) != (base >> 8)) {  // 改：用 base 比较
    additional_cycles = 1;
  } else {
    additional_cycles = 0;
  }
}

/* absolute, Y-indexed (3 字节)
 * 缩写: a,y
 * 使用寄存器 Y 的直接变址寻址. 16 位地址做为基地址, 与寄存器 Y 的内容相加
 */
/*
static inline void cpu_addressing_absolute_y() {
    op_address = (memory_read_word(cpu.pc) + cpu.y) & 0xffff;
    op_value = memory_read_byte(op_address);
    cpu.pc += 2;
    if ((op_address >> 8) != (cpu.pc >> 8)) {
        additional_cycles = 1;
    }
    else {
        additional_cycles = 0;
    }
}
*/
//修改版使用base
static inline void cpu_addressing_absolute_y() {
  uint16_t base = memory_read_word(cpu.pc);  // 新增
  op_address = (base + cpu.y) & 0xffff;      // 改
  op_value = memory_read_byte(op_address);
  cpu.pc += 2;
  if ((op_address >> 8) != (base >> 8)) {  // 改
    additional_cycles = 1;
  } else {
    additional_cycles = 0;
  }
}
/* relative (2 字节)
 * 缩写: label
 * 相对寻址. 用于条件转移指令. 指令第二字节为偏移量, 可正可负.
 */
/*
static inline void cpu_addressing_relative() {
    op_address = memory_read_byte(cpu.pc);
    cpu.pc++;
    if (op_address & 0x80) { op_address -= 0x100; }
    op_address += cpu.pc;
    if ((op_address >> 8) != (cpu.pc >> 8)) {
        additional_cycles = 1;
    }
    else {
        additional_cycles = 0;
    }
}
*/

static inline void cpu_addressing_relative() {
  op_address = memory_read_byte(cpu.pc);
  cpu.pc++;
  if (op_address & 0x80) { op_address -= 0x100; }
  op_address += cpu.pc;
  // additional_cycles 由分支 handler 在 taken 时设置
}
/* indirect (3 字节)
 * 缩写: (a)
 * 间接寻址. 对应地址内存单元中的数做为地址.
 */
static inline void cpu_addressing_indirect() {
  uint16_t arg_addr = memory_read_word(cpu.pc);

  /* 据说这是 6502 的 Bug */
  if ((arg_addr & 0xff) == 0xff) {
    // 有 Bug 的情况下
    op_address = (memory_read_byte(arg_addr & 0xff00) << 8) + memory_read_byte(arg_addr);
  } else {
    // 正常情况下
    op_address = memory_read_word(arg_addr);
  }
  cpu.pc += 2;
  additional_cycles = 0;
}

/* indirect, X-indexed (2 字节)
 * 缩写: (d,x)
 * 先变址 X 后间接寻址. 以 X 做为变址, 与基地址相加, 然后间接寻址
 */
static inline void cpu_addressing_indirect_x() {
  uint8_t arg_addr = memory_read_byte(cpu.pc);
  op_address = (memory_read_byte((arg_addr + cpu.x + 1) & 0xff) << 8) | memory_read_byte((arg_addr + cpu.x) & 0xff);
  op_value = memory_read_byte(op_address);
  cpu.pc++;
  additional_cycles = 0;
}

/* indirect, Y-indexed (2 字节)
 * 缩写: (d),y
 * 后变址 Y 间接寻址. 对操作数中的零页地址先做一次间接寻址, 得到 16 位地址, 再与 Y 相加, 对相加后得到的地址进行直接寻址.
 */
/*
static inline void cpu_addressing_indirect_y() {
    uint8_t arg_addr = memory_read_byte(cpu.pc);
    op_address = (((memory_read_byte((arg_addr + 1) & 0xff) << 8) | memory_read_byte(arg_addr)) + cpu.y) & 0xffff;
    op_value = memory_read_byte(op_address);
    cpu.pc++;
    if ((op_address >> 8) != (cpu.pc >> 8)) {
        additional_cycles = 1;
    }
    else {
        additional_cycles = 0;
    }
}
*/
//修改版
static inline void cpu_addressing_indirect_y() {
  uint8_t arg_addr = memory_read_byte(cpu.pc);
  uint16_t base = ((memory_read_byte((arg_addr + 1) & 0xff) << 8) | memory_read_byte(arg_addr));
  op_address = (base + cpu.y) & 0xffff;
  op_value = memory_read_byte(op_address);
  cpu.pc++;
  if ((op_address >> 8) != (base >> 8)) {  // 改
    additional_cycles = 1;
  } else {
    additional_cycles = 0;
  }
}


/*store  专用寻址（不读取目标地址，避免 PPU $2007 幽灵读取）     **************/
static inline void cpu_addressing_zeropage_store() {
  op_address = memory_read_byte(cpu.pc);
  cpu.pc++;
  additional_cycles = 0;
}

static inline void cpu_addressing_zeropage_x_store() {
  op_address = (memory_read_byte(cpu.pc) + cpu.x) & 0xff;
  cpu.pc++;
  additional_cycles = 0;
}

static inline void cpu_addressing_zeropage_y_store() {
  op_address = (memory_read_byte(cpu.pc) + cpu.y) & 0xff;
  cpu.pc++;
  additional_cycles = 0;
}

static inline void cpu_addressing_absolute_store() {
  uint16_t base = memory_read_word(cpu.pc);
  op_address = base;
  cpu.pc += 2;
  additional_cycles = 0;
}

/*
static inline void cpu_addressing_absolute_x_store() {
    uint16_t base = memory_read_word(cpu.pc);
    op_address = base + cpu.x;
    cpu.pc += 2;
    if ((op_address >> 8) != (base >> 8)) {               //用base比较
        additional_cycles = 1;
    } else {
        additional_cycles = 0;
    }
}
*/

//2026.11.21修改三目童子修改
static inline void cpu_addressing_absolute_x_store() {
  op_address = memory_read_word(cpu.pc) + cpu.x;
  cpu.pc += 2;
  additional_cycles = 0;  // STA abs,X 恒 5
}

/*
static inline void cpu_addressing_absolute_y_store() {
    uint16_t base = memory_read_word(cpu.pc);
    op_address = (base + cpu.y) & 0xffff;
    cpu.pc += 2;
    if ((op_address >> 8) != (base >> 8)) {                //用base比较
        additional_cycles = 1;
    } else {
        additional_cycles = 0;
    }
}
*/
//2026.11.21修改三目童子修改
static inline void cpu_addressing_absolute_y_store() {
  op_address = memory_read_word(cpu.pc) + cpu.y;
  cpu.pc += 2;
  additional_cycles = 0;  // STA abs,X 恒 5
}

static inline void cpu_addressing_indirect_x_store() {
  uint8_t arg_addr = memory_read_byte(cpu.pc);
  op_address = (memory_read_byte((arg_addr + cpu.x + 1) & 0xff) << 8) | memory_read_byte((arg_addr + cpu.x) & 0xff);
  cpu.pc++;
  additional_cycles = 0;
}

/*
static inline void cpu_addressing_indirect_y_store() {
    uint8_t arg_addr = memory_read_byte(cpu.pc);
    uint16_t base = ((memory_read_byte((arg_addr + 1) & 0xff) << 8) | memory_read_byte(arg_addr));
    op_address = (base + cpu.y) & 0xffff;
    cpu.pc++;
    if ((op_address >> 8) != (base >> 8)) {
        additional_cycles = 1;
    } else {
        additional_cycles = 0;
    }
}
*/
//2026.11.21修改三目童子修改
static inline void cpu_addressing_indirect_y_store() {
  uint8_t arg_addr = memory_read_byte(cpu.pc);
  uint16_t base = (uint16_t)memory_read_byte((arg_addr + 1) & 0xff) << 8 | memory_read_byte(arg_addr);
  op_address = (base + cpu.y) & 0xffff;
  cpu.pc++;
  additional_cycles = 0;  // STA (zp),Y 恒 6
}

/*
static inline void cpu_addressing_indirect_y_store() {
  op_address = memory_read_byte(cpu.pc) + cpu.y;
  cpu.pc++;
  additional_cycles = 0;
}
*/
//****************


/* CPU 指令 ************************************************************/

/* ALU ******/

static inline void cpu_ora() {
  cpu.a |= op_value;
  cpu_checknz(cpu.a);
}

static inline void cpu_and() {
  cpu.a &= op_value;
  cpu_checknz(cpu.a);
}

static inline void cpu_eor() {
  cpu.a ^= op_value;
  cpu_checknz(cpu.a);
}

/*     ////////////
static inline void cpu_asl() {
    cpu_modify_flag(FLAG_CARRY, op_value & 0x80);
    op_value <<= 1;
    cpu_checknz(op_value);
    memory_write_byte(op_address, op_value);
}
*/
static inline void cpu_asl() {
  uint8_t orig = op_value;
  cpu_modify_flag(FLAG_CARRY, op_value & 0x80);
  op_value <<= 1;
  cpu_checknz(op_value);
  //memory_write_byte(op_address, op_value);
  cpu_rmw_store(orig, op_value);
}

static inline void cpu_asla() {
  cpu_modify_flag(FLAG_CARRY, cpu.a & 0x80);
  cpu.a <<= 1;
  cpu_checknz(cpu.a);
}

/*   /////////////
static inline void cpu_rol() {
    uint8_t tmp = cpu.p & FLAG_CARRY;
    cpu_modify_flag(FLAG_CARRY, op_value & 0x80);
    op_value <<= 1;
    op_value |= tmp ? 1 : 0;
    memory_write_byte(op_address, op_value);
    cpu_checknz(op_value);
}
*/
static inline void cpu_rol() {
  uint8_t orig = op_value;
  uint8_t tmp = cpu.p & FLAG_CARRY;
  cpu_modify_flag(FLAG_CARRY, op_value & 0x80);
  op_value <<= 1;
  op_value |= tmp ? 1 : 0;
  //memory_write_byte(op_address, op_value);
  cpu_rmw_store(orig, op_value);
  cpu_checknz(op_value);
}

static inline void cpu_rola() {
  uint8_t tmp = cpu.p & FLAG_CARRY;
  cpu_modify_flag(FLAG_CARRY, cpu.a & 0x80);
  cpu.a <<= 1;
  cpu.a |= tmp ? 1 : 0;
  cpu_checknz(cpu.a);
}

/*        ////////////////////////
static inline void cpu_ror() {
    uint8_t tmp = cpu.p & FLAG_CARRY;
    cpu_modify_flag(FLAG_CARRY, op_value & 0x01);
    op_value >>= 1;
    op_value |= (tmp ? 1 : 0) << 7;
    memory_write_byte(op_address, op_value);
    cpu_checknz(op_value);
}
*/
static inline void cpu_ror() {
  uint8_t orig = op_value;
  uint8_t tmp = cpu.p & FLAG_CARRY;
  cpu_modify_flag(FLAG_CARRY, op_value & 0x01);
  op_value >>= 1;
  op_value |= (tmp ? 1 : 0) << 7;
  //memory_write_byte(op_address, op_value);
  cpu_rmw_store(orig, op_value);
  cpu_checknz(op_value);
}

static inline void cpu_rora() {
  uint8_t tmp = cpu.p & FLAG_CARRY;
  cpu_modify_flag(FLAG_CARRY, cpu.a & 0x01);
  cpu.a >>= 1;
  cpu.a |= (tmp ? 1 : 0) << 7;
  cpu_checknz(cpu.a);
}

/* //////////
static inline void cpu_lsr() {
    cpu_modify_flag(FLAG_CARRY, op_value & 0x01);
    op_value >>= 1;
    memory_write_byte(op_address, op_value);
    cpu_checknz(op_value);
}
*/
static inline void cpu_lsr() {
  uint8_t orig = op_value;
  cpu_modify_flag(FLAG_CARRY, op_value & 0x01);
  op_value >>= 1;
  //memory_write_byte(op_address, op_value);
  cpu_rmw_store(orig, op_value);
  cpu_checknz(op_value);
}


static inline void cpu_lsra() {
  cpu_modify_flag(FLAG_CARRY, cpu.a & 0x01);
  cpu.a >>= 1;
  cpu_checknz(cpu.a);
}

static inline void cpu_adc() {
  uint16_t tmp;
  tmp = op_value + cpu.a + ((cpu.p & FLAG_CARRY) ? 1 : 0);
  cpu_modify_flag(FLAG_CARRY, tmp & 0xff00);
  cpu_modify_flag(FLAG_OVERFLOW, ((op_value ^ tmp) & (cpu.a ^ tmp)) & 0x80);
  cpu.a = (uint8_t)(tmp & 0xff);
  cpu_checknz(cpu.a);
}

static inline void cpu_sbc() {
  uint16_t tmp;
  tmp = cpu.a - op_value - (1 - ((cpu.p & FLAG_CARRY) ? 1 : 0));
  cpu_modify_flag(FLAG_CARRY, (tmp & 0xff00) == 0);
  cpu_modify_flag(FLAG_OVERFLOW, ((cpu.a ^ op_value) & (cpu.a ^ tmp)) & 0x80);
  cpu.a = (uint8_t)(tmp & 0xff);
  cpu_checknz(cpu.a);
}

/* Branching ******/
/*
static inline void cpu_bmi() { if (cpu.p & FLAG_NEGATIVE) { cpu.pc = op_address; } }
static inline void cpu_bcs() { if (cpu.p & FLAG_CARRY) { cpu.pc = op_address; } }
static inline void cpu_beq() { if (cpu.p & FLAG_ZERO) { cpu.pc = op_address; } }
static inline void cpu_bvs() { if (cpu.p & FLAG_OVERFLOW) { cpu.pc = op_address; } }

static inline void cpu_bpl() { if (!(cpu.p & FLAG_NEGATIVE)) { cpu.pc = op_address; } }
static inline void cpu_bcc() { if (!(cpu.p & FLAG_CARRY)) { cpu.pc = op_address; } }
static inline void cpu_bne() { if (!(cpu.p & FLAG_ZERO)) { cpu.pc = op_address; } }
static inline void cpu_bvc() { if (!(cpu.p & FLAG_OVERFLOW)) { cpu.pc = op_address; } }
*/
static inline void cpu_bmi() {
  if (cpu.p & FLAG_NEGATIVE) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
static inline void cpu_bcs() {
  if (cpu.p & FLAG_CARRY) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
static inline void cpu_beq() {
  if (cpu.p & FLAG_ZERO) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
static inline void cpu_bvs() {
  if (cpu.p & FLAG_OVERFLOW) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}

static inline void cpu_bpl() {
  if (!(cpu.p & FLAG_NEGATIVE)) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
static inline void cpu_bcc() {
  if (!(cpu.p & FLAG_CARRY)) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
static inline void cpu_bne() {
  if (!(cpu.p & FLAG_ZERO)) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
static inline void cpu_bvc() {
  if (!(cpu.p & FLAG_OVERFLOW)) {
    additional_cycles = 1;
    if ((op_address >> 8) != (cpu.pc >> 8)) additional_cycles++;
    cpu.pc = op_address;
  }
}
/* Comapre ******/

static inline void cpu_bit() {
  cpu_modify_flag(FLAG_OVERFLOW, op_value & 0x40);
  cpu_modify_flag(FLAG_NEGATIVE, op_value & 0x80);
  cpu_modify_flag(FLAG_ZERO, !(op_value & cpu.a));
}

static inline void cpu_cmp() {
  int tmpc = cpu.a - op_value;
  cpu_modify_flag(FLAG_CARRY, tmpc >= 0);
  cpu_checknz((uint8_t)tmpc);
}

static inline void cpu_cpx() {
  int tmpc = cpu.x - op_value;
  cpu_modify_flag(FLAG_CARRY, tmpc >= 0);
  cpu_checknz((uint8_t)tmpc);
}

static inline void cpu_cpy() {
  int tmpc = cpu.y - op_value;
  cpu_modify_flag(FLAG_CARRY, tmpc >= 0);
  cpu_checknz((uint8_t)tmpc);
}

/* Flag ******/

static inline void cpu_clc() {
  cpu_modify_flag(FLAG_CARRY, 0);
}
static inline void cpu_cli() {
  cpu_modify_flag(FLAG_INTERRUPT, 0);
}
static inline void cpu_cld() {
  cpu_modify_flag(FLAG_DECIMAL, 0);
}
static inline void cpu_clv() {
  cpu_modify_flag(FLAG_OVERFLOW, 0);
}
static inline void cpu_sec() {
  cpu_modify_flag(FLAG_CARRY, 1);
}
static inline void cpu_sei() {
  cpu_modify_flag(FLAG_INTERRUPT, 1);
}
static inline void cpu_sed() {
  cpu_modify_flag(FLAG_DECIMAL, 1);
}

/* Inc & Dec ******/
/*       /////////////
static inline void cpu_dec() {
    uint8_t tmp = op_value - 1;
    memory_write_byte(op_address, tmp);
    cpu_checknz(tmp);
}
*/
static inline void cpu_dec() {
  uint8_t orig = op_value;
  uint8_t tmp = op_value - 1;
  //memory_write_byte(op_address, tmp);
  cpu_rmw_store(orig, tmp);
  cpu_checknz(tmp);
}

static inline void cpu_dex() {
  cpu.x--;
  cpu_checknz(cpu.x);
}

static inline void cpu_dey() {
  cpu.y--;
  cpu_checknz(cpu.y);
}

/*  /////////////
static inline void cpu_inc() {
    uint8_t tmp = op_value + 1;
    memory_write_byte(op_address, tmp);
    cpu_checknz(tmp);
}
*/
static inline void cpu_inc() {
  uint8_t orig = op_value;
  uint8_t tmp = op_value + 1;
  //memory_write_byte(op_address, tmp);
  cpu_rmw_store(orig, tmp);
  cpu_checknz(tmp);
}

static inline void cpu_inx() {
  cpu.x++;
  cpu_checknz(cpu.x);
}

static inline void cpu_iny() {
  cpu.y++;
  cpu_checknz(cpu.y);
}

/* Load & Store ******/

static inline void cpu_lda() {
  cpu.a = op_value;
  cpu_checknz(cpu.a);
}
static inline void cpu_ldx() {
  cpu.x = op_value;
  cpu_checknz(cpu.x);
}
static inline void cpu_ldy() {
  cpu.y = op_value;
  cpu_checknz(cpu.y);
}
static inline void cpu_sta() {
  memory_write_byte(op_address, cpu.a);
}
static inline void cpu_stx() {
  memory_write_byte(op_address, cpu.x);
}
static inline void cpu_sty() {
  memory_write_byte(op_address, cpu.y);
}

/* Misc ******/

static inline void cpu_nop() {}

/* Stack & Jump ******/

static inline void cpu_pha() {
  cpu_stack_push_byte(cpu.a);
}
static inline void cpu_php() {
  cpu_stack_push_byte(cpu.p | 0x30);
}
static inline void cpu_pla() {
  cpu.a = cpu_stack_pop_byte();
  cpu_checknz(cpu.a);
}
static inline void cpu_plp() {
  cpu.p = (cpu_stack_pop_byte() & 0xef) | 0x20;
}
static inline void cpu_rts() {
  cpu.pc = cpu_stack_pop_word() + 1;
}
static inline void cpu_rti() {
  //cpu.p = cpu_stack_pop_byte() | FLAG_UNUSED;
  //cpu.p = cpu_stack_pop_byte() & ~FLAG_BREAK;
  cpu.p = (cpu_stack_pop_byte() & ~FLAG_BREAK) | FLAG_UNUSED;
  cpu.pc = cpu_stack_pop_word();
}
static inline void cpu_jmp() {
  cpu.pc = op_address;
}
static inline void cpu_jsr() {
  cpu_stack_push_word(cpu.pc - 1);
  cpu.pc = op_address;
}
/*
static inline void cpu_brk() {
    cpu_stack_push_word(cpu.pc - 1);
    cpu_stack_push_byte(cpu.p);
    cpu.p |= FLAG_UNUSED | FLAG_BREAK;
    cpu.pc = memory_read_word(0xfffe); // NMI 中断
}
*/
static inline void cpu_brk() {
  cpu_stack_push_word(cpu.pc + 1);  // PC已经+1了，再+1 = BRK+2
  cpu.B = 1;                        // 先设B
  cpu.U = 1;                       // ← 补这句，别依赖继承
  cpu_stack_push_byte(cpu.p);       // 再压P（此时P含B=1）
  cpu.I = 1;                        // 设I
  cpu.pc = memory_read_word(0xfffe);
}

/* Transfer ******/

static inline void cpu_tax() {
  cpu.x = cpu.a;
  cpu_checknz(cpu.x);
}
static inline void cpu_tay() {
  cpu.y = cpu.a;
  cpu_checknz(cpu.y);
}
static inline void cpu_txa() {
  cpu.a = cpu.x;
  cpu_checknz(cpu.a);
}
static inline void cpu_tya() {
  cpu.a = cpu.y;
  cpu_checknz(cpu.a);
}
static inline void cpu_tsx() {
  cpu.x = cpu.sp;
  cpu_checknz(cpu.x);
}
static inline void cpu_txs() {
  cpu.sp = cpu.x;
}

/* Undocumented Opcodes: 未实现 ******/
void cpu_nop_imm(void) {
  cpu_addressing_immediate();
  cpu_nop();
}
void cpu_nop_zp(void) {
  cpu_addressing_zeropage();
  cpu_nop();
}
void cpu_nop_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_nop();
}
void cpu_nop_acc(void) {
  cpu_addressing_accumulator();
  cpu_nop();
}
void cpu_nop_abs(void) {
  cpu_addressing_absolute();
  cpu_nop();
}
void cpu_nop_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_nop();
}

/* ---------- ORA ---------- */
void cpu_ora_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_ora();
}
void cpu_ora_zp(void) {
  cpu_addressing_zeropage();
  cpu_ora();
}
void cpu_ora_imm(void) {
  cpu_addressing_immediate();
  cpu_ora();
}
void cpu_ora_abs(void) {
  cpu_addressing_absolute();
  cpu_ora();
}
void cpu_ora_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_ora();
}
void cpu_ora_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_ora();
}
void cpu_ora_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_ora();
}
void cpu_ora_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_ora();
}

/* ---------- AND ---------- */
void cpu_and_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_and();
}
void cpu_and_zp(void) {
  cpu_addressing_zeropage();
  cpu_and();
}
void cpu_and_imm(void) {
  cpu_addressing_immediate();
  cpu_and();
}
void cpu_and_abs(void) {
  cpu_addressing_absolute();
  cpu_and();
}
void cpu_and_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_and();
}
void cpu_and_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_and();
}
void cpu_and_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_and();
}
void cpu_and_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_and();
}

/* ---------- EOR ---------- */
void cpu_eor_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_eor();
}
void cpu_eor_zp(void) {
  cpu_addressing_zeropage();
  cpu_eor();
}
void cpu_eor_imm(void) {
  cpu_addressing_immediate();
  cpu_eor();
}
void cpu_eor_abs(void) {
  cpu_addressing_absolute();
  cpu_eor();
}
void cpu_eor_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_eor();
}
void cpu_eor_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_eor();
}
void cpu_eor_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_eor();
}
void cpu_eor_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_eor();
}

/* ---------- ADC ---------- */
void cpu_adc_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_adc();
}
void cpu_adc_zp(void) {
  cpu_addressing_zeropage();
  cpu_adc();
}
void cpu_adc_imm(void) {
  cpu_addressing_immediate();
  cpu_adc();
}
void cpu_adc_abs(void) {
  cpu_addressing_absolute();
  cpu_adc();
}
void cpu_adc_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_adc();
}
void cpu_adc_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_adc();
}
void cpu_adc_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_adc();
}
void cpu_adc_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_adc();
}

/* ---------- STA ---------- */
/*
void cpu_sta_ind_x(void) { cpu_addressing_indirect_x();  cpu_sta(); }
void cpu_sta_zp(void) { cpu_addressing_zeropage();    cpu_sta(); }
void cpu_sta_abs(void) { cpu_addressing_absolute();    cpu_sta(); }
void cpu_sta_ind_y(void) { cpu_addressing_indirect_y();  cpu_sta(); }
void cpu_sta_zp_x(void) { cpu_addressing_zeropage_x();  cpu_sta(); }
void cpu_sta_abs_y(void) { cpu_addressing_absolute_y();  cpu_sta(); }
void cpu_sta_abs_x(void) { cpu_addressing_absolute_x();  cpu_sta(); }
*/
//修改版
void cpu_sta_ind_x(void) {
  cpu_addressing_indirect_x_store();
  cpu_sta();
}
void cpu_sta_zp(void) {
  cpu_addressing_zeropage_store();
  cpu_sta();
}
void cpu_sta_abs(void) {
  cpu_addressing_absolute_store();
  cpu_sta();
}
void cpu_sta_ind_y(void) {
  cpu_addressing_indirect_y_store();
  cpu_sta();
}
void cpu_sta_zp_x(void) {
  cpu_addressing_zeropage_x_store();
  cpu_sta();
}
void cpu_sta_abs_y(void) {
  cpu_addressing_absolute_y_store();
  cpu_sta();
}
void cpu_sta_abs_x(void) {
  cpu_addressing_absolute_x_store();
  cpu_sta();
}


/* ---------- STX ---------- */
/*
void cpu_stx_zp(void) { cpu_addressing_zeropage();    cpu_stx(); }
void cpu_stx_abs(void) { cpu_addressing_absolute();    cpu_stx(); }
void cpu_stx_zp_y(void) { cpu_addressing_zeropage_y();  cpu_stx(); }
*/
//修改版
void cpu_stx_zp(void) {
  cpu_addressing_zeropage_store();
  cpu_stx();
}
void cpu_stx_abs(void) {
  cpu_addressing_absolute_store();
  cpu_stx();
}
void cpu_stx_zp_y(void) {
  cpu_addressing_zeropage_y_store();
  cpu_stx();
}

/* ---------- STY ---------- */
/*
void cpu_sty_zp(void) { cpu_addressing_zeropage();    cpu_sty(); }
void cpu_sty_abs(void) { cpu_addressing_absolute();    cpu_sty(); }
void cpu_sty_zp_x(void) { cpu_addressing_zeropage_x();  cpu_sty(); }
*/
//修改版
void cpu_sty_zp(void) {
  cpu_addressing_zeropage_store();
  cpu_sty();
}
void cpu_sty_abs(void) {
  cpu_addressing_absolute_store();
  cpu_sty();
}
void cpu_sty_zp_x(void) {
  cpu_addressing_zeropage_x_store();
  cpu_sty();
}

/* ---------- LDA ---------- */
void cpu_lda_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_lda();
}
void cpu_lda_zp(void) {
  cpu_addressing_zeropage();
  cpu_lda();
}
void cpu_lda_imm(void) {
  cpu_addressing_immediate();
  cpu_lda();
}
void cpu_lda_abs(void) {
  cpu_addressing_absolute();
  cpu_lda();
}
void cpu_lda_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_lda();
}
void cpu_lda_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_lda();
}
void cpu_lda_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_lda();
}
void cpu_lda_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_lda();
}

/* ---------- LDX ---------- */
void cpu_ldx_imm(void) {
  cpu_addressing_immediate();
  cpu_ldx();
}
void cpu_ldx_zp(void) {
  cpu_addressing_zeropage();
  cpu_ldx();
}
void cpu_ldx_abs(void) {
  cpu_addressing_absolute();
  cpu_ldx();
}
void cpu_ldx_zp_y(void) {
  cpu_addressing_zeropage_y();
  cpu_ldx();
}
void cpu_ldx_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_ldx();
}

/* ---------- LDY ---------- */
void cpu_ldy_imm(void) {
  cpu_addressing_immediate();
  cpu_ldy();
}
void cpu_ldy_zp(void) {
  cpu_addressing_zeropage();
  cpu_ldy();
}
void cpu_ldy_abs(void) {
  cpu_addressing_absolute();
  cpu_ldy();
}
void cpu_ldy_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_ldy();
}
void cpu_ldy_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_ldy();
}

/* ---------- CMP ---------- */
void cpu_cmp_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_cmp();
}
void cpu_cmp_zp(void) {
  cpu_addressing_zeropage();
  cpu_cmp();
}
void cpu_cmp_imm(void) {
  cpu_addressing_immediate();
  cpu_cmp();
}
void cpu_cmp_abs(void) {
  cpu_addressing_absolute();
  cpu_cmp();
}
void cpu_cmp_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_cmp();
}
void cpu_cmp_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_cmp();
}
void cpu_cmp_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_cmp();
}
void cpu_cmp_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_cmp();
}

/* ---------- CPX ---------- */
void cpu_cpx_imm(void) {
  cpu_addressing_immediate();
  cpu_cpx();
}
void cpu_cpx_zp(void) {
  cpu_addressing_zeropage();
  cpu_cpx();
}
void cpu_cpx_abs(void) {
  cpu_addressing_absolute();
  cpu_cpx();
}

/* ---------- CPY ---------- */
void cpu_cpy_imm(void) {
  cpu_addressing_immediate();
  cpu_cpy();
}
void cpu_cpy_zp(void) {
  cpu_addressing_zeropage();
  cpu_cpy();
}
void cpu_cpy_abs(void) {
  cpu_addressing_absolute();
  cpu_cpy();
}

/* ---------- SBC ---------- */
void cpu_sbc_ind_x(void) {
  cpu_addressing_indirect_x();
  cpu_sbc();
}
void cpu_sbc_zp(void) {
  cpu_addressing_zeropage();
  cpu_sbc();
}
void cpu_sbc_imm(void) {
  cpu_addressing_immediate();
  cpu_sbc();
}
void cpu_sbc_abs(void) {
  cpu_addressing_absolute();
  cpu_sbc();
}
void cpu_sbc_ind_y(void) {
  cpu_addressing_indirect_y();
  cpu_sbc();
}
void cpu_sbc_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_sbc();
}
void cpu_sbc_abs_y(void) {
  cpu_addressing_absolute_y();
  cpu_sbc();
}
void cpu_sbc_abs_x(void) {
  cpu_addressing_absolute_x();
  cpu_sbc();
}

/* ---------- BIT ---------- */
void cpu_bit_zp(void) {
  cpu_addressing_zeropage();
  cpu_bit();
}
void cpu_bit_abs(void) {
  cpu_addressing_absolute();
  cpu_bit();
}

/* ---------- ASL ---------- */
void cpu_asl_zp(void) {
  cpu_addressing_zeropage();
  cpu_asl();
}
void cpu_asl_acc(void) {
  cpu_addressing_accumulator();
  cpu_asla();
}
void cpu_asl_abs(void) {
  cpu_addressing_absolute();
  cpu_asl();
}
void cpu_asl_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_asl();
}
//void cpu_asl_abs_x(void) { cpu_addressing_absolute_x();  cpu_asl(); }
//修改三目童子时修改
void cpu_asl_abs_x(void) {
  cpu_addressing_absolute_x_rmw();
  cpu_asl();
}

/* ---------- ROL ---------- */
void cpu_rol_zp(void) {
  cpu_addressing_zeropage();
  cpu_rol();
}
void cpu_rol_acc(void) {
  cpu_addressing_accumulator();
  cpu_rola();
}
void cpu_rol_abs(void) {
  cpu_addressing_absolute();
  cpu_rol();
}
void cpu_rol_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_rol();
}
//void cpu_rol_abs_x(void) { cpu_addressing_absolute_x();  cpu_rol(); }
//修改三目童子时修改
void cpu_rol_abs_x(void) {
  cpu_addressing_absolute_x_rmw();
  cpu_rol();
}

/* ---------- LSR ---------- */
void cpu_lsr_zp(void) {
  cpu_addressing_zeropage();
  cpu_lsr();
}
void cpu_lsr_acc(void) {
  cpu_addressing_accumulator();
  cpu_lsra();
}
void cpu_lsr_abs(void) {
  cpu_addressing_absolute();
  cpu_lsr();
}
void cpu_lsr_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_lsr();
}
//void cpu_lsr_abs_x(void) { cpu_addressing_absolute_x();  cpu_lsr(); }
//修改三目童子时修改
void cpu_lsr_abs_x(void) {
  cpu_addressing_absolute_x_rmw();
  cpu_lsr();
}

/* ---------- ROR ---------- */
void cpu_ror_zp(void) {
  cpu_addressing_zeropage();
  cpu_ror();
}
void cpu_ror_acc(void) {
  cpu_addressing_accumulator();
  cpu_rora();
}
void cpu_ror_abs(void) {
  cpu_addressing_absolute();
  cpu_ror();
}
void cpu_ror_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_ror();
}
//void cpu_ror_abs_x(void) { cpu_addressing_absolute_x();  cpu_ror(); }
//修改三目童子时修改
void cpu_ror_abs_x(void) {
  cpu_addressing_absolute_x_rmw();
  cpu_ror();
}

/* ---------- DEC ---------- */
void cpu_dec_zp(void) {
  cpu_addressing_zeropage();
  cpu_dec();
}
void cpu_dec_abs(void) {
  cpu_addressing_absolute();
  cpu_dec();
}
void cpu_dec_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_dec();
}
//void cpu_dec_abs_x(void) { cpu_addressing_absolute_x();  cpu_dec(); }
//修改三目童子时修改
void cpu_dec_abs_x(void) {
  cpu_addressing_absolute_x_rmw();
  cpu_dec();
}

/* ---------- INC ---------- */
void cpu_inc_zp(void) {
  cpu_addressing_zeropage();
  cpu_inc();
}
void cpu_inc_abs(void) {
  cpu_addressing_absolute();
  cpu_inc();
}
void cpu_inc_zp_x(void) {
  cpu_addressing_zeropage_x();
  cpu_inc();
}
//void cpu_inc_abs_x(void) { cpu_addressing_absolute_x();  cpu_inc(); }
//修改三目童子时修改
void cpu_inc_abs_x(void) {
  cpu_addressing_absolute_x_rmw();
  cpu_inc();
}

/* ---------- 控制流 ---------- */
void cpu_brk_imp(void) {
  cpu_addressing_implied();
  cpu_brk();
}

/*
void cpu_jsr_abs(void) {
  cpu_addressing_absolute();
  cpu_jsr();
}
*/
//修改三目童子时修改jump
void cpu_jsr_abs(void) {
  cpu_addressing_absolute_jump();   // 原为 cpu_addressing_absolute()
  cpu_jsr();
}


void cpu_rts_imp(void) {
  cpu_addressing_implied();
  cpu_rts();
}
void cpu_rti_imp(void) {
  cpu_addressing_implied();
  cpu_rti();
}
/*
void cpu_jmp_abs(void) {
  cpu_addressing_absolute();
  cpu_jmp();
}
*/
//修改三目童子时修改jump
void cpu_jmp_abs(void) {
  cpu_addressing_absolute_jump();   // 原为 cpu_addressing_absolute()
  cpu_jmp();
}

void cpu_jmp_ind(void) {
  cpu_addressing_indirect();
  cpu_jmp();
}

/* ---------- 分支 ---------- */
void cpu_bpl_rel(void) {
  cpu_addressing_relative();
  cpu_bpl();
}
void cpu_bmi_rel(void) {
  cpu_addressing_relative();
  cpu_bmi();
}
void cpu_bvc_rel(void) {
  cpu_addressing_relative();
  cpu_bvc();
}
void cpu_bvs_rel(void) {
  cpu_addressing_relative();
  cpu_bvs();
}
void cpu_bcc_rel(void) {
  cpu_addressing_relative();
  cpu_bcc();
}
void cpu_bcs_rel(void) {
  cpu_addressing_relative();
  cpu_bcs();
}
void cpu_bne_rel(void) {
  cpu_addressing_relative();
  cpu_bne();
}
void cpu_beq_rel(void) {
  cpu_addressing_relative();
  cpu_beq();
}

/* ---------- 寄存器传输 ---------- */
void cpu_txa_imp(void) {
  cpu_addressing_implied();
  cpu_txa();
}
void cpu_tya_imp(void) {
  cpu_addressing_implied();
  cpu_tya();
}
void cpu_txs_imp(void) {
  cpu_addressing_implied();
  cpu_txs();
}
void cpu_tay_imp(void) {
  cpu_addressing_implied();
  cpu_tay();
}
void cpu_tax_imp(void) {
  cpu_addressing_implied();
  cpu_tax();
}
void cpu_tsx_imp(void) {
  cpu_addressing_implied();
  cpu_tsx();
}

/* ---------- 标志 / 栈 ---------- */
void cpu_php_imp(void) {
  cpu_addressing_implied();
  cpu_php();
}
void cpu_plp_imp(void) {
  cpu_addressing_implied();
  cpu_plp();
}
void cpu_pha_imp(void) {
  cpu_addressing_implied();
  cpu_pha();
}
void cpu_pla_imp(void) {
  cpu_addressing_implied();
  cpu_pla();
}
void cpu_clc_imp(void) {
  cpu_addressing_implied();
  cpu_clc();
}
void cpu_sec_imp(void) {
  cpu_addressing_implied();
  cpu_sec();
}
void cpu_sei_imp(void) {
  cpu_addressing_implied();
  cpu_sei();
}
void cpu_clv_imp(void) {
  cpu_addressing_implied();
  cpu_clv();
}
void cpu_cld_imp(void) {
  cpu_addressing_implied();
  cpu_cld();
}
void cpu_sed_imp(void) {
  cpu_addressing_implied();
  cpu_sed();
}
void cpu_inx_imp(void) {
  cpu_addressing_implied();
  cpu_inx();
}
void cpu_iny_imp(void) {
  cpu_addressing_implied();
  cpu_iny();
}
void cpu_dex_imp(void) {
  cpu_addressing_implied();
  cpu_dex();
}
void cpu_dey_imp(void) {
  cpu_addressing_implied();
  cpu_dey();
}

void cpu_cli_impl(void) {
  cpu_cli();
}

// 2) 未实现指令的专用 handler
static void cpu_illegal(void) {
  if (cur_opcode != illegal_last) {          // 只报一次，不刷屏
    printf("未实现指令 0x%02X @ PC=%04X\n", cur_opcode, (unsigned)(cpu.pc - 1));
    illegal_last = cur_opcode;
  }
  cpu.pc--;      // 原地重复执行 → 机器停在这儿，不乱写内存
}

void cpu_init_table(void) {
  // 全部初始化为 NOP（1 cycle），防止未定义 opcode 崩溃
  /*
  for (int i = 0; i < 256; i++) {
    opcode_table[i].handler = cpu_nop;
    opcode_table[i].cycles = 1;
  }
  */
  // 3) 默认填充换成它，printf 判据整段删掉
for (int i = 0; i < 256; i++) {
  opcode_table[i].handler = cpu_illegal;
  opcode_table[i].cycles  = 1;
}

  // ===== 0x0x =====
  opcode_table[0x00] = (Instruction){ cpu_brk_imp, 7 };
  opcode_table[0x01] = (Instruction){ cpu_ora_ind_x, 6 };
  //opcode_table[0x04] = (Instruction){ cpu_nop_zp, 1 };
  opcode_table[0x04] = (Instruction){ cpu_nop_zp, 3 };
  opcode_table[0x05] = (Instruction){ cpu_ora_zp, 3 };
  opcode_table[0x06] = (Instruction){ cpu_asl_zp, 5 };
  opcode_table[0x08] = (Instruction){ cpu_php_imp, 3 };
  opcode_table[0x09] = (Instruction){ cpu_ora_imm, 2 };
  opcode_table[0x0A] = (Instruction){ cpu_asl_acc, 2 };
  //opcode_table[0x0C] = (Instruction){ cpu_nop_abs, 1 };
  opcode_table[0x0C] = (Instruction){ cpu_nop_abs, 4 };
  opcode_table[0x0D] = (Instruction){ cpu_ora_abs, 4 };
  opcode_table[0x0E] = (Instruction){ cpu_asl_abs, 6 };

  // ===== 0x1x =====
  opcode_table[0x10] = (Instruction){ cpu_bpl_rel, 2 };
  opcode_table[0x11] = (Instruction){ cpu_ora_ind_y, 5 };
  //opcode_table[0x14] = (Instruction){ cpu_nop_zp_x, 1 };
  opcode_table[0x14] = (Instruction){ cpu_nop_zp_x, 4 };
  opcode_table[0x15] = (Instruction){ cpu_ora_zp_x, 4 };
  opcode_table[0x16] = (Instruction){ cpu_asl_zp_x, 6 };
  opcode_table[0x18] = (Instruction){ cpu_clc_imp, 2 };
  opcode_table[0x19] = (Instruction){ cpu_ora_abs_y, 4 };
  //opcode_table[0x1A] = (Instruction){ cpu_nop_acc, 1 };
  opcode_table[0x1A] = (Instruction){ cpu_nop_acc, 2 };
  //opcode_table[0x1C] = (Instruction){ cpu_nop_abs_x, 1 };
  opcode_table[0x1C] = (Instruction){ cpu_nop_abs_x, 4 };
  opcode_table[0x1D] = (Instruction){ cpu_ora_abs_x, 4 };
  opcode_table[0x1E] = (Instruction){ cpu_asl_abs_x, 7 };

  // ===== 0x2x =====
  opcode_table[0x20] = (Instruction){ cpu_jsr_abs, 6 };
  opcode_table[0x21] = (Instruction){ cpu_and_ind_x, 6 };
  opcode_table[0x24] = (Instruction){ cpu_bit_zp, 3 };
  opcode_table[0x25] = (Instruction){ cpu_and_zp, 3 };
  opcode_table[0x26] = (Instruction){ cpu_rol_zp, 5 };
  //opcode_table[0x28] = (Instruction){ cpu_plp_imp,    3 };
  //周期错误已修改
  opcode_table[0x28] = (Instruction){ cpu_plp_imp, 4 };
  opcode_table[0x29] = (Instruction){ cpu_and_imm, 2 };
  opcode_table[0x2A] = (Instruction){ cpu_rol_acc, 2 };
  opcode_table[0x2C] = (Instruction){ cpu_bit_abs, 4 };
  //opcode_table[0x2D] = (Instruction){ cpu_and_abs,    2 };
  //周期错误已修改
  opcode_table[0x2D] = (Instruction){ cpu_and_abs, 4 };
  opcode_table[0x2E] = (Instruction){ cpu_rol_abs, 6 };

  // ===== 0x3x =====
  opcode_table[0x30] = (Instruction){ cpu_bmi_rel, 2 };
  opcode_table[0x31] = (Instruction){ cpu_and_ind_y, 5 };
  //opcode_table[0x34] = (Instruction){ cpu_nop_zp_x, 1 };
  opcode_table[0x34] = (Instruction){ cpu_nop_zp_x, 4 };
  opcode_table[0x35] = (Instruction){ cpu_and_zp_x, 4 };
  opcode_table[0x36] = (Instruction){ cpu_rol_zp_x, 6 };
  opcode_table[0x38] = (Instruction){ cpu_sec_imp, 2 };
  opcode_table[0x39] = (Instruction){ cpu_and_abs_y, 4 };
  //opcode_table[0x3A] = (Instruction){ cpu_nop_acc, 1 };
  opcode_table[0x3A] = (Instruction){ cpu_nop_acc, 2 };
  //opcode_table[0x3C] = (Instruction){ cpu_nop_abs_x, 1 };
  opcode_table[0x3C] = (Instruction){ cpu_nop_abs_x, 4 };
  opcode_table[0x3D] = (Instruction){ cpu_and_abs_x, 4 };
  opcode_table[0x3E] = (Instruction){ cpu_rol_abs_x, 7 };

  // ===== 0x4x =====
  opcode_table[0x40] = (Instruction){ cpu_rti_imp, 6 };
  opcode_table[0x41] = (Instruction){ cpu_eor_ind_x, 6 };
  //opcode_table[0x44] = (Instruction){ cpu_nop_zp, 1 };
  opcode_table[0x44] = (Instruction){ cpu_nop_zp, 3 };
  opcode_table[0x45] = (Instruction){ cpu_eor_zp, 3 };
  opcode_table[0x46] = (Instruction){ cpu_lsr_zp, 5 };
  opcode_table[0x48] = (Instruction){ cpu_pha_imp, 3 };
  opcode_table[0x49] = (Instruction){ cpu_eor_imm, 2 };
  opcode_table[0x4A] = (Instruction){ cpu_lsr_acc, 2 };
  opcode_table[0x4C] = (Instruction){ cpu_jmp_abs, 3 };
  opcode_table[0x4D] = (Instruction){ cpu_eor_abs, 4 };
  opcode_table[0x4E] = (Instruction){ cpu_lsr_abs, 6 };

  // ===== 0x5x =====
  opcode_table[0x50] = (Instruction){ cpu_bvc_rel, 2 };
  opcode_table[0x51] = (Instruction){ cpu_eor_ind_y, 5 };
  //opcode_table[0x54] = (Instruction){ cpu_nop_zp_x, 1 };
  opcode_table[0x54] = (Instruction){ cpu_nop_zp_x, 4 };
  opcode_table[0x55] = (Instruction){ cpu_eor_zp_x, 4 };
  opcode_table[0x56] = (Instruction){ cpu_lsr_zp_x, 6 };
  opcode_table[0x58] = (Instruction){ cpu_cli_impl, 2 };
  opcode_table[0x59] = (Instruction){ cpu_eor_abs_y, 4 };
  //opcode_table[0x5A] = (Instruction){ cpu_nop_acc, 1 };
  opcode_table[0x5A] = (Instruction){ cpu_nop_acc, 2 };
  //opcode_table[0x5C] = (Instruction){ cpu_nop_abs_x, 1 };
  opcode_table[0x5C] = (Instruction){ cpu_nop_abs_x, 4 };
  opcode_table[0x5D] = (Instruction){ cpu_eor_abs_x, 4 };
  opcode_table[0x5E] = (Instruction){ cpu_lsr_abs_x, 7 };

  // ===== 0x6x =====
  opcode_table[0x60] = (Instruction){ cpu_rts_imp, 6 };
  opcode_table[0x61] = (Instruction){ cpu_adc_ind_x, 6 };
  //opcode_table[0x64] = (Instruction){ cpu_nop_zp, 1 };
  opcode_table[0x64] = (Instruction){ cpu_nop_zp, 3 };
  opcode_table[0x65] = (Instruction){ cpu_adc_zp, 3 };
  opcode_table[0x66] = (Instruction){ cpu_ror_zp, 5 };
  opcode_table[0x68] = (Instruction){ cpu_pla_imp, 4 };
  opcode_table[0x69] = (Instruction){ cpu_adc_imm, 2 };
  opcode_table[0x6A] = (Instruction){ cpu_ror_acc, 2 };
  opcode_table[0x6C] = (Instruction){ cpu_jmp_ind, 5 };
  opcode_table[0x6D] = (Instruction){ cpu_adc_abs, 4 };
  opcode_table[0x6E] = (Instruction){ cpu_ror_abs, 6 };

  // ===== 0x7x =====
  opcode_table[0x70] = (Instruction){ cpu_bvs_rel, 2 };
  opcode_table[0x71] = (Instruction){ cpu_adc_ind_y, 5 };
  //opcode_table[0x74] = (Instruction){ cpu_nop_zp, 1 };
  //opcode_table[0x74] = (Instruction){ cpu_nop_zp, 4 };
  opcode_table[0x74] = (Instruction){ cpu_nop_zp_x, 4 };   // NOP $zp,X
  opcode_table[0x75] = (Instruction){ cpu_adc_zp_x, 4 };
  opcode_table[0x76] = (Instruction){ cpu_ror_zp_x, 6 };
  opcode_table[0x78] = (Instruction){ cpu_sei_imp, 2 };
  opcode_table[0x79] = (Instruction){ cpu_adc_abs_y, 4 };
  //opcode_table[0x7A] = (Instruction){ cpu_nop_acc, 1 };
  opcode_table[0x7A] = (Instruction){ cpu_nop_acc, 2 };
  //opcode_table[0x7C] = (Instruction){ cpu_nop_abs_x, 1 };
  opcode_table[0x7C] = (Instruction){ cpu_nop_abs_x, 4 };
  opcode_table[0x7D] = (Instruction){ cpu_adc_abs_x, 4 };
  opcode_table[0x7E] = (Instruction){ cpu_ror_abs_x, 7 };

  // ===== 0x8x =====
  //opcode_table[0x80] = (Instruction){ cpu_nop_imm, 1 };
  opcode_table[0x80] = (Instruction){ cpu_nop_imm, 2 };
  opcode_table[0x81] = (Instruction){ cpu_sta_ind_x, 6 };
  opcode_table[0x82] = (Instruction){ cpu_nop_imm, 2 };   // NOP #imm  2
  opcode_table[0x84] = (Instruction){ cpu_sty_zp, 3 };
  opcode_table[0x85] = (Instruction){ cpu_sta_zp, 3 };
  opcode_table[0x86] = (Instruction){ cpu_stx_zp, 3 };
  opcode_table[0x88] = (Instruction){ cpu_dey_imp, 2 };
  opcode_table[0x89] = (Instruction){ cpu_nop_imm, 2 };   // NOP #imm  2
  opcode_table[0x8A] = (Instruction){ cpu_txa_imp, 2 };
  opcode_table[0x8C] = (Instruction){ cpu_sty_abs, 4 };
  opcode_table[0x8D] = (Instruction){ cpu_sta_abs, 4 };
  opcode_table[0x8E] = (Instruction){ cpu_stx_abs, 4 };

  // ===== 0x9x =====
  opcode_table[0x90] = (Instruction){ cpu_bcc_rel, 2 };
  opcode_table[0x91] = (Instruction){ cpu_sta_ind_y, 6 };
  opcode_table[0x94] = (Instruction){ cpu_sty_zp_x, 4 };
  opcode_table[0x95] = (Instruction){ cpu_sta_zp_x, 4 };
  opcode_table[0x96] = (Instruction){ cpu_stx_zp_y, 4 };
  opcode_table[0x98] = (Instruction){ cpu_tya_imp, 2 };
  opcode_table[0x99] = (Instruction){ cpu_sta_abs_y, 5 };
  opcode_table[0x9A] = (Instruction){ cpu_txs_imp, 2 };
  opcode_table[0x9D] = (Instruction){ cpu_sta_abs_x, 5 };

  // ===== 0xAx =====
  opcode_table[0xA0] = (Instruction){ cpu_ldy_imm, 2 };
  opcode_table[0xA1] = (Instruction){ cpu_lda_ind_x, 6 };
  opcode_table[0xA2] = (Instruction){ cpu_ldx_imm, 2 };
  opcode_table[0xA4] = (Instruction){ cpu_ldy_zp, 3 };
  opcode_table[0xA5] = (Instruction){ cpu_lda_zp, 3 };
  opcode_table[0xA6] = (Instruction){ cpu_ldx_zp, 3 };
  opcode_table[0xA8] = (Instruction){ cpu_tay_imp, 2 };
  opcode_table[0xA9] = (Instruction){ cpu_lda_imm, 2 };
  opcode_table[0xAA] = (Instruction){ cpu_tax_imp, 2 };
  opcode_table[0xAC] = (Instruction){ cpu_ldy_abs, 4 };
  opcode_table[0xAD] = (Instruction){ cpu_lda_abs, 4 };
  opcode_table[0xAE] = (Instruction){ cpu_ldx_abs, 4 };

  // ===== 0xBx =====
  opcode_table[0xB0] = (Instruction){ cpu_bcs_rel, 2 };
  opcode_table[0xB1] = (Instruction){ cpu_lda_ind_y, 5 };
  opcode_table[0xB4] = (Instruction){ cpu_ldy_zp_x, 4 };
  opcode_table[0xB5] = (Instruction){ cpu_lda_zp_x, 4 };
  opcode_table[0xB6] = (Instruction){ cpu_ldx_zp_y, 4 };
  opcode_table[0xB8] = (Instruction){ cpu_clv_imp, 2 };
  opcode_table[0xB9] = (Instruction){ cpu_lda_abs_y, 4 };
  opcode_table[0xBA] = (Instruction){ cpu_tsx_imp, 2 };
  opcode_table[0xBC] = (Instruction){ cpu_ldy_abs_x, 4 };
  opcode_table[0xBD] = (Instruction){ cpu_lda_abs_x, 4 };
  opcode_table[0xBE] = (Instruction){ cpu_ldx_abs_y, 4 };

  // ===== 0xCx =====
  opcode_table[0xC0] = (Instruction){ cpu_cpy_imm, 2 };
  opcode_table[0xC1] = (Instruction){ cpu_cmp_ind_x, 6 };
  opcode_table[0xC2] = (Instruction){ cpu_nop_imm, 2 };   // NOP #imm  2
  opcode_table[0xC4] = (Instruction){ cpu_cpy_zp, 3 };
  opcode_table[0xC5] = (Instruction){ cpu_cmp_zp, 3 };
  opcode_table[0xC6] = (Instruction){ cpu_dec_zp, 5 };
  opcode_table[0xC8] = (Instruction){ cpu_iny_imp, 2 };
  opcode_table[0xC9] = (Instruction){ cpu_cmp_imm, 2 };
  opcode_table[0xCA] = (Instruction){ cpu_dex_imp, 2 };
  opcode_table[0xCC] = (Instruction){ cpu_cpy_abs, 4 };
  opcode_table[0xCD] = (Instruction){ cpu_cmp_abs, 4 };
  opcode_table[0xCE] = (Instruction){ cpu_dec_abs, 6 };

  // ===== 0xDx =====
  opcode_table[0xD0] = (Instruction){ cpu_bne_rel, 2 };
  opcode_table[0xD1] = (Instruction){ cpu_cmp_ind_y, 5 };
  //opcode_table[0xD4] = (Instruction){ cpu_nop_zp_x, 1 };
  opcode_table[0xD4] = (Instruction){ cpu_nop_zp_x, 4 };
  //opcode_table[0xD5] = (Instruction){ cpu_cmp_zp_x,   5 };
  //周期错误已修改
  opcode_table[0xD5] = (Instruction){ cpu_cmp_zp_x, 4 };
  opcode_table[0xD6] = (Instruction){ cpu_dec_zp_x, 6 };
  opcode_table[0xD8] = (Instruction){ cpu_cld_imp, 2 };
  opcode_table[0xD9] = (Instruction){ cpu_cmp_abs_y, 4 };
  //opcode_table[0xDA] = (Instruction){ cpu_nop_acc, 1 };
  opcode_table[0xDA] = (Instruction){ cpu_nop_acc, 2 };
  //opcode_table[0xDC] = (Instruction){ cpu_nop_abs_x, 1 };
  opcode_table[0xDC] = (Instruction){ cpu_nop_abs_x, 4 };
  opcode_table[0xDD] = (Instruction){ cpu_cmp_abs_x, 4 };
  opcode_table[0xDE] = (Instruction){ cpu_dec_abs_x, 7 };

  // ===== 0xEx =====
  opcode_table[0xE0] = (Instruction){ cpu_cpx_imm, 2 };
  opcode_table[0xE1] = (Instruction){ cpu_sbc_ind_x, 6 };
  opcode_table[0xE2] = (Instruction){ cpu_nop_imm, 2 };   // NOP #imm  2
  opcode_table[0xE4] = (Instruction){ cpu_cpx_zp, 3 };
  opcode_table[0xE5] = (Instruction){ cpu_sbc_zp, 3 };
  opcode_table[0xE6] = (Instruction){ cpu_inc_zp, 5 };
  opcode_table[0xE8] = (Instruction){ cpu_inx_imp, 2 };
  opcode_table[0xE9] = (Instruction){ cpu_sbc_imm, 2 };
  opcode_table[0xEA] = (Instruction){ cpu_nop_acc, 2 };
  opcode_table[0xEC] = (Instruction){ cpu_cpx_abs, 4 };
  opcode_table[0xED] = (Instruction){ cpu_sbc_abs, 4 };
  opcode_table[0xEE] = (Instruction){ cpu_inc_abs, 6 };

  // ===== 0xFx =====
  opcode_table[0xF0] = (Instruction){ cpu_beq_rel, 2 };
  opcode_table[0xF1] = (Instruction){ cpu_sbc_ind_y, 5 };
  //opcode_table[0xF4] = (Instruction){ cpu_nop_zp_x, 1 };
  opcode_table[0xF4] = (Instruction){ cpu_nop_zp_x, 4 };
  opcode_table[0xF5] = (Instruction){ cpu_sbc_zp_x, 4 };
  opcode_table[0xF6] = (Instruction){ cpu_inc_zp_x, 6 };
  opcode_table[0xF8] = (Instruction){ cpu_sed_imp, 2 };
  opcode_table[0xF9] = (Instruction){ cpu_sbc_abs_y, 4 };
  //opcode_table[0xFA] = (Instruction){ cpu_nop_acc, 1 };
  opcode_table[0xFA] = (Instruction){ cpu_nop_acc, 2 };
  //opcode_table[0xFC] = (Instruction){ cpu_nop_abs_x, 1 };
  opcode_table[0xFC] = (Instruction){ cpu_nop_abs_x, 4 };
  opcode_table[0xFD] = (Instruction){ cpu_sbc_abs_x, 4 };
  opcode_table[0xFE] = (Instruction){ cpu_inc_abs_x, 7 };
}
/****************************************************************************************/

uint64_t cpu_clock() {
  return cpu_cycles;
}

/* CPU 运行指定 Cycle */

/*
void cpu_run(int cycles) {
    int tmp = cycles;
    uint8_t opcode;
    while (cycles > 0) {
        opcode = memory_read_byte(cpu.pc);
        cpu.pc++;

        //additional_cycles = 0;

        // 取一次结构体，避免两次寻址
        Instruction* ins = &opcode_table[opcode];
        //ins = &opcode_table[opcode];
        ins->handler();

        cycles -= (int)ins->cycles + additional_cycles;
    }

    cpu_cycles += tmp - cycles;
}
*/

/*
void cpu_run(int cycles) {
    uint8_t opcode;
    int tmp = cycles;
    while(cycles > 0) {
        // 仅供调试时使用
        // printf("PC: %x\t", cpu.pc);
        //////

        opcode = memory_read_byte(cpu.pc);

        // 仅供调试时使用
        // printf("%x\t", opcode);
        // disasm_once(cartridge.prg_rom, (cpu.pc - 0x8000) % prg_rom_size);
        //////

        cpu.pc++;

        switch(opcode) {
             // STEP 1: 根据寻址方式取出操作数
             // STEP 2: 执行对应指令
             // STEP 3: 更新 cycles
             //
            case 0x00: cpu_addressing_implied();     cpu_brk();  cycles -= 7; break;
            case 0x01: cpu_addressing_indirect_x();  cpu_ora();  cycles -= 6; break;
            case 0x04: cpu_addressing_zeropage();    cpu_nop();  cycles -= 1; break;
            case 0x05: cpu_addressing_zeropage();    cpu_ora();  cycles -= 3; break;
            case 0x06: cpu_addressing_zeropage();    cpu_asl();  cycles -= 5; break;
            case 0x08: cpu_addressing_implied();     cpu_php();  cycles -= 3; break;
            case 0x09: cpu_addressing_immediate();   cpu_ora();  cycles -= 2; break;
            case 0x0A: cpu_addressing_accumulator(); cpu_asla(); cycles -= 2; break;
            case 0x0C: cpu_addressing_absolute();    cpu_nop();  cycles -= 1; break;
            case 0x0D: cpu_addressing_absolute();    cpu_ora();  cycles -= 4; break;
            case 0x0E: cpu_addressing_absolute();    cpu_asl();  cycles -= 6; break;
            case 0x10: cpu_addressing_relative();    cpu_bpl();  cycles -= 2; break;
            case 0x11: cpu_addressing_indirect_y();  cpu_ora();  cycles -= 5; break;
            case 0x14: cpu_addressing_zeropage_x();  cpu_nop();  cycles -= 1; break;
            case 0x15: cpu_addressing_zeropage_x();  cpu_ora();  cycles -= 4; break;
            case 0x16: cpu_addressing_zeropage_x();  cpu_asl();  cycles -= 6; break;
            case 0x18: cpu_addressing_implied();     cpu_clc();  cycles -= 2; break;
            case 0x19: cpu_addressing_absolute_y();  cpu_ora();  cycles -= 4; break;
            case 0x1A: cpu_addressing_accumulator(); cpu_nop();  cycles -= 1; break;
            case 0x1C: cpu_addressing_absolute_x();  cpu_nop();  cycles -= 1; break;
            case 0x1D: cpu_addressing_absolute_x();  cpu_ora();  cycles -= 4; break;
            case 0x1E: cpu_addressing_absolute_x();  cpu_asl();  cycles -= 7; break;
            case 0x20: cpu_addressing_absolute();    cpu_jsr();  cycles -= 6; break;
            case 0x21: cpu_addressing_indirect_x();  cpu_and();  cycles -= 6; break;
            case 0x24: cpu_addressing_zeropage();    cpu_bit();  cycles -= 3; break;
            case 0x25: cpu_addressing_zeropage();    cpu_and();  cycles -= 3; break;
            case 0x26: cpu_addressing_zeropage();    cpu_rol();  cycles -= 5; break;
            case 0x28: cpu_addressing_implied();     cpu_plp();  cycles -= 3; break;
            case 0x29: cpu_addressing_immediate();   cpu_and();  cycles -= 2; break;
            case 0x2A: cpu_addressing_accumulator(); cpu_rola(); cycles -= 2; break;
            case 0x2C: cpu_addressing_absolute();    cpu_bit();  cycles -= 4; break;
            case 0x2D: cpu_addressing_absolute();    cpu_and();  cycles -= 2; break;
            case 0x2E: cpu_addressing_absolute();    cpu_rol();  cycles -= 6; break;
            case 0x30: cpu_addressing_relative();    cpu_bmi();  cycles -= 2; break;
            case 0x31: cpu_addressing_indirect_y();  cpu_and();  cycles -= 5; break;
            case 0x34: cpu_addressing_zeropage_x();  cpu_nop();  cycles -= 1; break;
            case 0x35: cpu_addressing_zeropage_x();  cpu_and();  cycles -= 4; break;
            case 0x36: cpu_addressing_zeropage_x();  cpu_rol();  cycles -= 6; break;
            case 0x38: cpu_addressing_implied();     cpu_sec();  cycles -= 2; break;
            case 0x39: cpu_addressing_absolute_y();  cpu_and();  cycles -= 4; break;
            case 0x3A: cpu_addressing_accumulator(); cpu_nop();  cycles -= 1; break;
            case 0x3C: cpu_addressing_absolute_x();  cpu_nop();  cycles -= 1; break;
            case 0x3D: cpu_addressing_absolute_x();  cpu_and();  cycles -= 4; break;
            case 0x3E: cpu_addressing_absolute_x();  cpu_rol();  cycles -= 7; break;
            case 0x40: cpu_addressing_implied();     cpu_rti();  cycles -= 6; break;
            case 0x41: cpu_addressing_indirect_x();  cpu_eor();  cycles -= 6; break;
            case 0x44: cpu_addressing_zeropage();    cpu_nop();  cycles -= 1; break;
            case 0x45: cpu_addressing_zeropage();    cpu_eor();  cycles -= 3; break;
            case 0x46: cpu_addressing_zeropage();    cpu_lsr();  cycles -= 5; break;
            case 0x48: cpu_addressing_implied();     cpu_pha();  cycles -= 3; break;
            case 0x49: cpu_addressing_immediate();   cpu_eor();  cycles -= 2; break;
            case 0x4A: cpu_addressing_accumulator(); cpu_lsra(); cycles -= 2; break;
            case 0x4C: cpu_addressing_absolute();    cpu_jmp();  cycles -= 3; break;
            case 0x4D: cpu_addressing_absolute();    cpu_eor();  cycles -= 4; break;
            case 0x4E: cpu_addressing_absolute();    cpu_lsr();  cycles -= 6; break;
            case 0x50: cpu_addressing_relative();    cpu_bvc();  cycles -= 2; break;
            case 0x51: cpu_addressing_indirect_y();  cpu_eor();  cycles -= 5; break;
            case 0x54: cpu_addressing_zeropage_x();  cpu_nop();  cycles -= 1; break;
            case 0x55: cpu_addressing_zeropage_x();  cpu_eor();  cycles -= 4; break;
            case 0x56: cpu_addressing_zeropage_x();  cpu_lsr();  cycles -= 6; break;
            case 0x59: cpu_addressing_absolute_y();  cpu_eor();  cycles -= 4; break;
            case 0x5A: cpu_addressing_accumulator(); cpu_nop();  cycles -= 1; break;
            case 0x5C: cpu_addressing_absolute_x();  cpu_nop();  cycles -= 1; break;
            case 0x5D: cpu_addressing_absolute_x();  cpu_eor();  cycles -= 4; break;
            case 0x5E: cpu_addressing_absolute_x();  cpu_lsr();  cycles -= 7; break;
            case 0x60: cpu_addressing_implied();     cpu_rts();  cycles -= 6; break;
            case 0x61: cpu_addressing_indirect_x();  cpu_adc();  cycles -= 6; break;
            case 0x64: cpu_addressing_zeropage();    cpu_nop();  cycles -= 1; break;
            case 0x65: cpu_addressing_zeropage();    cpu_adc();  cycles -= 3; break;
            case 0x66: cpu_addressing_zeropage();    cpu_ror();  cycles -= 5; break;
            case 0x68: cpu_addressing_implied();     cpu_pla();  cycles -= 4; break;
            case 0x69: cpu_addressing_immediate();   cpu_adc();  cycles -= 2; break;
            case 0x6A: cpu_addressing_accumulator(); cpu_rora(); cycles -= 2; break;
            case 0x6C: cpu_addressing_indirect();    cpu_jmp();  cycles -= 5; break;
            case 0x6D: cpu_addressing_absolute();    cpu_adc();  cycles -= 4; break;
            case 0x6E: cpu_addressing_absolute();    cpu_ror();  cycles -= 6; break;
            case 0x70: cpu_addressing_relative();    cpu_bvs();  cycles -= 2; break;
            case 0x71: cpu_addressing_indirect_y();  cpu_adc();  cycles -= 5; break;
            case 0x74: cpu_addressing_zeropage();    cpu_nop();  cycles -= 1; break;
            case 0x75: cpu_addressing_zeropage_x();  cpu_adc();  cycles -= 4; break;
            case 0x76: cpu_addressing_zeropage_x();  cpu_ror();  cycles -= 6; break;
            case 0x78: cpu_addressing_implied();     cpu_sei();  cycles -= 2; break;
            case 0x79: cpu_addressing_absolute_y();  cpu_adc();  cycles -= 4; break;
            case 0x7A: cpu_addressing_accumulator(); cpu_nop();  cycles -= 1; break;
            case 0x7C: cpu_addressing_absolute_x();  cpu_nop();  cycles -= 1; break;
            case 0x7D: cpu_addressing_absolute_x();    cpu_adc();  cycles -= 4; break;
            case 0x7E: cpu_addressing_absolute_x();    cpu_ror();  cycles -= 7; break;
            case 0x80: cpu_addressing_immediate();   cpu_nop();  cycles -= 1; break;
            case 0x81: cpu_addressing_indirect_x();  cpu_sta();  cycles -= 6; break;
            case 0x84: cpu_addressing_zeropage();    cpu_sty();  cycles -= 3; break;
            case 0x85: cpu_addressing_zeropage();    cpu_sta();  cycles -= 3; break;
            case 0x86: cpu_addressing_zeropage();    cpu_stx();  cycles -= 3; break;
            case 0x88: cpu_addressing_implied();     cpu_dey();  cycles -= 2; break;
            case 0x8A: cpu_addressing_implied();     cpu_txa();  cycles -= 2; break;
            case 0x8C: cpu_addressing_absolute();    cpu_sty();  cycles -= 4; break;
            case 0x8D: cpu_addressing_absolute();    cpu_sta();  cycles -= 4; break;
            case 0x8E: cpu_addressing_absolute();    cpu_stx();  cycles -= 4; break;
            case 0x90: cpu_addressing_relative();    cpu_bcc();  cycles -= 2; break;
            case 0x91: cpu_addressing_indirect_y();  cpu_sta();  cycles -= 6; break;
            case 0x94: cpu_addressing_zeropage_x();  cpu_sty();  cycles -= 4; break;
            case 0x95: cpu_addressing_zeropage_x();  cpu_sta();  cycles -= 4; break;
            case 0x96: cpu_addressing_zeropage_y();  cpu_stx();  cycles -= 4; break;
            case 0x98: cpu_addressing_implied();     cpu_tya();  cycles -= 2; break;
            case 0x99: cpu_addressing_absolute_y();    cpu_sta();  cycles -= 5; break;
            case 0x9A: cpu_addressing_implied();     cpu_txs();  cycles -= 2; break;
            case 0x9D: cpu_addressing_absolute_x();  cpu_sta();  cycles -= 5; break;
            case 0xA0: cpu_addressing_immediate();   cpu_ldy();  cycles -= 2; break;
            case 0xA1: cpu_addressing_indirect_x();  cpu_lda();  cycles -= 6; break;
            case 0xA2: cpu_addressing_immediate();   cpu_ldx();  cycles -= 2; break;
            case 0xA4: cpu_addressing_zeropage();    cpu_ldy();  cycles -= 3; break;
            case 0xA5: cpu_addressing_zeropage();    cpu_lda();  cycles -= 3; break;
            case 0xA6: cpu_addressing_zeropage();    cpu_ldx();  cycles -= 3; break;
            case 0xA8: cpu_addressing_implied();     cpu_tay();  cycles -= 3; break;
            case 0xA9: cpu_addressing_immediate();   cpu_lda();  cycles -= 2; break;
            case 0xAA: cpu_addressing_implied();     cpu_tax();  cycles -= 2; break;
            case 0xAC: cpu_addressing_absolute();    cpu_ldy();  cycles -= 4; break;
            case 0xAD: cpu_addressing_absolute();    cpu_lda();  cycles -= 4; break;
            case 0xAE: cpu_addressing_absolute();    cpu_ldx();  cycles -= 4; break;
            case 0xB0: cpu_addressing_relative();    cpu_bcs();  cycles -= 2; break;
            case 0xB1: cpu_addressing_indirect_y();  cpu_lda();  cycles -= 5; break;
            case 0xB4: cpu_addressing_zeropage_x();  cpu_ldy();  cycles -= 4; break;
            case 0xB5: cpu_addressing_zeropage_x();  cpu_lda();  cycles -= 4; break;
            case 0xB6: cpu_addressing_zeropage_y();  cpu_ldx();  cycles -= 4; break;
            case 0xB8: cpu_addressing_implied();     cpu_clv();  cycles -= 2; break;
            case 0xB9: cpu_addressing_absolute_y();  cpu_lda();  cycles -= 4; break;
            case 0xBA: cpu_addressing_implied();     cpu_tsx();  cycles -= 2; break;
            case 0xBC: cpu_addressing_absolute_x();  cpu_ldy();  cycles -= 4; break;
            case 0xBD: cpu_addressing_absolute_x();  cpu_lda();  cycles -= 4; break;
            case 0xBE: cpu_addressing_absolute_y();  cpu_ldx();  cycles -= 4; break;
            case 0xC0: cpu_addressing_immediate();   cpu_cpy();  cycles -= 2; break;
            case 0xC1: cpu_addressing_indirect_x();  cpu_cmp();  cycles -= 6; break;
            case 0xC4: cpu_addressing_zeropage();    cpu_cpy();  cycles -= 3; break;
            case 0xC5: cpu_addressing_zeropage();    cpu_cmp();  cycles -= 3; break;
            case 0xC6: cpu_addressing_zeropage();    cpu_dec();  cycles -= 5; break;
            case 0xC8: cpu_addressing_implied();     cpu_iny();  cycles -= 2; break;
            case 0xC9: cpu_addressing_immediate();   cpu_cmp();  cycles -= 2; break;
            case 0xCA: cpu_addressing_implied();     cpu_dex();  cycles -= 2; break;
            case 0xCC: cpu_addressing_absolute();    cpu_cpy();  cycles -= 4; break;
            case 0xCD: cpu_addressing_absolute();    cpu_cmp();  cycles -= 4; break;
            case 0xCE: cpu_addressing_absolute();    cpu_dec();  cycles -= 6; break;
            case 0xD0: cpu_addressing_relative();    cpu_bne();  cycles -= 2; break;
            case 0xD1: cpu_addressing_indirect_y();  cpu_cmp();  cycles -= 5; break;
            case 0xD4: cpu_addressing_zeropage_x();  cpu_nop();  cycles -= 1; break;
            case 0xD5: cpu_addressing_zeropage_x();  cpu_cmp();  cycles -= 5; break;
            case 0xD6: cpu_addressing_zeropage_x();  cpu_dec();  cycles -= 6; break;
            case 0xD8: cpu_addressing_implied();     cpu_cld();  cycles -= 2; break;
            case 0xD9: cpu_addressing_absolute_y();  cpu_cmp();  cycles -= 4; break;
            case 0xDA: cpu_addressing_accumulator(); cpu_nop();  cycles -= 1; break;
            case 0xDC: cpu_addressing_absolute_x();  cpu_nop();  cycles -= 1; break;
            case 0xDD: cpu_addressing_absolute_x();  cpu_cmp();  cycles -= 4; break;
            case 0xDE: cpu_addressing_absolute_x();  cpu_dec();  cycles -= 7; break;
            case 0xE0: cpu_addressing_immediate();   cpu_cpx();  cycles -= 2; break;
            case 0xE1: cpu_addressing_indirect_x();  cpu_sbc();  cycles -= 6; break;
            case 0xE4: cpu_addressing_zeropage();    cpu_cpx();  cycles -= 3; break;
            case 0xE5: cpu_addressing_zeropage();    cpu_sbc();  cycles -= 3; break;
            case 0xE6: cpu_addressing_zeropage();    cpu_inc();  cycles -= 5; break;
            case 0xE8: cpu_addressing_implied();     cpu_inx();  cycles -= 2; break;
            case 0xE9: cpu_addressing_immediate();   cpu_sbc();  cycles -= 2; break;
            case 0xEA: cpu_addressing_accumulator(); cpu_nop();  cycles -= 2; break;
            case 0xEC: cpu_addressing_absolute();    cpu_cpx();  cycles -= 4; break;
            case 0xED: cpu_addressing_absolute();    cpu_sbc();  cycles -= 4; break;
            case 0xEE: cpu_addressing_absolute();    cpu_inc();  cycles -= 6; break;
            case 0xF0: cpu_addressing_relative();    cpu_beq();  cycles -= 2; break;
            case 0xF1: cpu_addressing_indirect_y();  cpu_sbc();  cycles -= 5; break;
            case 0xF4: cpu_addressing_zeropage_x();  cpu_nop();  cycles -= 1; break;
            case 0xF5: cpu_addressing_zeropage_x();  cpu_sbc();  cycles -= 4; break;
            case 0xF6: cpu_addressing_zeropage_x();  cpu_inc();  cycles -= 6; break;
            case 0xF8: cpu_addressing_implied();     cpu_sed();  cycles -= 2; break;
            case 0xF9: cpu_addressing_absolute_y();  cpu_sbc();  cycles -= 4; break;
            case 0xFA: cpu_addressing_accumulator(); cpu_nop();  cycles -= 1; break;
            case 0xFC: cpu_addressing_absolute_x();  cpu_nop();  cycles -= 1; break;
            case 0xFD: cpu_addressing_absolute_x();  cpu_sbc();  cycles -= 4; break;
            case 0xFE: cpu_addressing_absolute_x();  cpu_inc();  cycles -= 7; break;
            default:
                break;
        }
        cycles -= additional_cycles;
    }
    cpu_cycles += tmp - cycles;
}
*/

void cpu_unset_flag(uint8_t flag) {
  /*
	uint8_t tem = 1;
	tem = ~(tem << flag);
	cpu.p &= tem;
	*/
  // 直接在一行内完成：移位 -> 取反 -> 与运算
  cpu.p &= ~(1 << flag);
}

/*
void cpu_interrupt() {
    if(ppu_generate_nmi()) {
        //SetFlag(B, 0);
		//SetFlag(U, 1);
		//SetFlag(I, 1);
        //cpu.p |= FLAG_INTERRUPT;
        cpu.p &= (~FLAG_BREAK);
        cpu.p |= FLAG_UNUSED;; 
        cpu_unset_flag(5);
        cpu_stack_push_word(cpu.pc);
        cpu_stack_push_byte(cpu.p);
        cpu.pc = memory_read_word(0xfffa);
    }
}
*/

/* NMI：边沿触发，不可屏蔽，由PPU VBlank拉高触发 */
static inline void cpu_nmi(void) {
  /*
    cpu_stack_push_word(cpu.pc);     // 压PC
    cpu.U = 1;                // bit5=1（硬件保留）
    cpu.B = 0;                // bit4=0（NMI不置B）                    // 设U
                       // 清B（NMI不是BRK）
    cpu_stack_push_byte(cpu.p);      // 压P
    cpu.I = 1;                     // 设I（屏蔽IRQ）
    cpu.pc = memory_read_word(0xfffa);
    cpu.irq_nmi = 0;          // 清除（边沿：只触发一次）
*/

  cpu.U = 1;  // bit5=1（硬件保留）
  cpu.B = 0;
  cpu_stack_push_word(cpu.pc);
  cpu_stack_push_byte(cpu.p);
  cpu.I = 1;  // 设I（屏蔽IRQ）
  cpu.pc = memory_read_word(0xfffa);
  cpu.irq_nmi = 0;
}

/* IRQ：电平触发，可屏蔽，由mapper/APU中断线拉高触发 */
static inline void cpu_irq(void) {
  //printf("irq!!!!!!!!!!!!!!!!!\n");
  cpu_stack_push_word(cpu.pc);  // 压PC
  cpu.U = 1;
  cpu.B = 0;                   // 设U
                               // 清B（外部IRQ不是BRK）
  cpu_stack_push_byte(cpu.p);  // 压P
  cpu.I = 1;                   // 设I
  //cpu.p |= (1<<2);
  cpu.pc = memory_read_word(0xfffe);
}

IRAM_ATTR void cpu_run(int cycles) {
  cycles += cpu_cycles;  // 吸收上轮剩余（负数=还欠的预算）
  int tmp = cycles;
  //int additional_cycles;
  uint8_t opcode;
  //printf(".........%d\n", cycles);
  while (cycles > 0) {
    bool nmi_taken = false;
    additional_cycles = 0;
    //uint8_t prev_I = (cpu.p & P_I) ? 1 : 0;  // 保存执行前的I
    uint8_t prev_I = cpu.I;  // 保存执行前的I

    // ---- 取指 ----
    opcode = memory_read_byte(cpu.pc);
    //printf("%d \n", opcode);
    cpu.pc++;
    cur_opcode = opcode;      // ← 补这一句
    cpu.write_burst = 0;
    // 👇 核心抓鬼代码
    /*
    if (opcode_table[opcode].handler == cpu_nop) {
      printf("抓到了！未实现的指令: 0x%02X, PC: 0x%04X\n", opcode, cpu.pc - 1);
    }
    */
    // ---- 执行 ----
    Instruction* ins = &opcode_table[opcode];
    ins->handler();

    // RTI(0x40)例外：恢复的I立即生效
    if (opcode == 0x40) {
      prev_I = cpu.I;
    }

    // ---- NMI检查 ----
    if (cpu.irq_nmi) {
      cpu_nmi();
      //cpu.irq_nmi = 0;          // 清标志（边沿：只触发一次）
      additional_cycles += 7;
      nmi_taken = true;
    }

    // ---- NMI延迟（VBlank中写$2000，下条指令边界才触发）----
    if (cpu.irq_nmi_delay && --cpu.irq_nmi_delay == 0) {
      cpu.irq_nmi = 1;
    }

    // ---- IRQ检查 ----
    // IRQ 是"多源合成的一根电平线"：mapper(如MMC3的irq_pending) 和 APU(frame/DMC) 各维护
    // 自己那一路的电平，在这里(唯一的消费点)做或，而不是两边都去写同一个 cpu.irq_pending。
    // 否则两边互相覆盖：游戏 VBlank 里 STA $4015 → apu 侧写 0 抹掉 mapper 已拉高的 IRQ；
    // 反过来 MMC3 的 ack($E000偶) 写 0 又会抹掉 APU 的电平，且 apu 侧不会周期性重算 → 永远进不去。
    // ack 各归各：MMC3 靠写 $E000 偶地址，APU 靠读 $4015 / 写 $4017 且 I=1 / 写 $4010 且 I=1。
    if (!nmi_taken && prev_I == 0 && (cpu.irq_pending || apu.irq_flag)) {
      cpu_irq();
      // 不清 irq_pending（电平：handler里手动ack）
      additional_cycles += 7;
    }

    // ---- 扣减 ----
    cycles -= (int)ins->cycles + additional_cycles;
  }
  //printf("cycles = %d  %d\n",cycles, tmp);
  //cpu_cycles += tmp - cycles;       // 存回余数
  cpu_cycles = cycles;
}
