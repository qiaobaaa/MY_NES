/* =============================================================================
 * save.h —— 存档（save state，整机状态快照）
 * -----------------------------------------------------------------------------
 * 一、这里存的是"模拟器的整机状态"，不是卡带电池档。
 *    save_ram($6000-$7FFF) 那一块叫 battery save，它只是被快照顺带搬走的
 *    一小块内存；本文件做的事是把 CPU / PPU / APU / RAM 全部冻成 28KB 字节流。
 *    两者名字别再混用，否则以后调试 MMC3 电池档会自己绕晕。
 *
 * 二、状态三分类（判断"该不该进文件"的唯一依据）：
 *    1) 权威状态(authoritative)：删掉它就等于死机，无法从别处推出来
 *       —— cpu.a/x/y/sp/pc/p、ppu.v/t/w/ram、apu 各通道寄存器、interal_ram…  ★必须存
 *    2) 派生状态(derived)：能由权威状态重算出来的中间量
 *       —— palette_rgb565 缓存、screen[]、bus 的 mapped_addr 缓存          ☆不必存（存了反而危险）
 *    3) 主机侧资源(host resource)：属于 ESP32，不属于 NES
 *       —— I2SClass apu_i2s、opcode_table 里的函数指针、cart.mapper 指针、
 *          apu_audio_seg / apu_frame_n / apu_n_frac（Bresenham 相位）        ✦永不序列化
 *       指针一旦写进文件，下次读回来就是一个指向别人家的地址，必炸。
 *
 * 三、为什么敢用"整块 memcpy"而不是逐字段序列化：
 *    CPU / PPU / APU 三个结构体全是 POD（只含整数位域和数组，一个指针都没有
 *    —— DMC.cur_address 是 CPU 地址而不是指针，这是本项目能偷懒的关键前提）。
 *    于是 a = b; 这种结构体赋值就是合法的逐元素拷贝，
 *    file.write(&blob, sizeof blob) 也是合法的字节流。
 *    护身符有三条，缺一条整块拷贝就会静默出错：
 *      ① 结构体里没有指针/虚表/浮点；
 *      ② 存和读用的是**同一个编译产物**（换编译器可能改 padding）；
 *      ③ 文件头里写着 version 和 blob_size，不匹配就直接拒收。
 *
 * 四、字段顺序为什么是"大 → 小"：
 *    把 uint8_t 塞在 int64_t 后面，编译器会为了对齐插进 7 字节 padding，
 *    布局一改 blob_size 就变，旧档全废。所以头部按 4 字节台阶往下排，
 *    最后用显式的 reserved 把尺寸补到 32 的整数倍 —— 显式占位远好过隐式 padding。
 *    （不要用 __attribute__((packed)) 去省这几字节：那会让热路径上的
 *      cpu.a/ppu.v 变成非对齐访问，为了 28KB 文件牺牲每帧性能，得不偿失。）
 * ============================================================================= */
#pragma once
#include <stdint.h>
#include <stddef.h>   // offsetof：CRC 覆盖范围要用它表达，不能写死 sizeof-28
#include "cpu.h"
#include "ppu.h"
#include "apu.h"
#include "io.h"
#include "bus.h"      // 这里能一次拿到 interal_ram / save_ram / open_buss / cart

/* ---- 存档槽命名：一个游戏一个档，档名 = ROM 全路径 + 后缀 -------------------
 * 例：/games/smb.nes  ->  /games/smb.nes.nes1
 * 选这个方案的理由：
 *   · 天然做到"每个游戏一个存档位"，不需要菜单、不需要槽号；
 *   · 换 ROM 自动换档，绝不会把 A 游戏的档套到 B 游戏头上；
 *   · .ino 的 scanDirectory() 只收 .nes/.NES 结尾，".nes1" 不会被菜单当游戏列出来。
 * 改 NES_STATE_SUFFIX 就等于改了存档格式版本，旧档会找不到，慎改。
 */
#define NES_STATE_SUFFIX   ".sav"
#define NES_STATE_PATH_MAX 192

/* ---- 文件身份三件套 -------------------------------------------------------- */
/* magic 用 char[4] 而不是 uint32_t：hexdump 时肉眼直接读到 "NES1" 四个字符，
 * 不用心算小端字节序。这是给自己调试用的，不是给机器用的。 */
#define NES_STATE_MAGIC    "NES1"
/* ==== version 这枚编号的含义，完全由本段注释规定，机器不参与解释 ==============
 * 约定（可以随便改，只要你自己的代码认它）：
 *   高 16 位 = 布局主版本：改了 NES_Snapshot_t 的字段顺序/类型就 +1；
 *   低 16 位 = 语义次版本：只改了模拟器行为（比如修正某个寄存器的初值）时 +1。
 *
 * 【现状】全工程只有两处引用它：save.cpp:168 原样写入文件头 +4，
 *   save.cpp:360 原样整 32 位相等比较。没有任何移位/掩码/大小比较。
 *   所以当前它是"整 32 位全等"的一枚身份印章：高 16 位 +1 会拒收旧档，
 *   低 16 位 +1 同样会拒收旧档 —— 两种写法的运行行为完全相同。
 *   换句话说 0x00010000 和 0x00000001 在今天没有任何功能差别，只是两个不同的数。
 *
 * 【若想让高/低 16 位分工真正生效】（次版本只告警、不拒收），改 save.cpp:360 一行：
 *   if ((nes_snapshot.hdr.version >> 16) != (NES_STATE_VERSION >> 16)) { ...reject... }
 *   不改也完全没问题，"全等"是最严格、最不容易骗过自己的策略。
 *
 * 【为什么主版本建议放高位】：整数的自然大小关系与"主版本优先"一致——
 *   0x0001FFFF < 0x00020000。将来若要做"接受不高于当前主版本的旧档"这类迁移，
 *   直接 < / > 比较即可；主版本若放低位，次版本递增会盖掉主版本的大小关系。
 *
 * 【关于 u 后缀】0x00010000 = 65536，落得进 int32，所以这里的 u 只是风格，删掉也能编译；
 *   它不像 0xEDB88320 那样属于"必须加"。留着是为了整份头文件风格一致。
 * ============================================================================= */
//#define NES_STATE_VERSION  0x00020000u   /* v2：sample_buffer 移出 APU，布局缩小 800B，旧档一律拒收 */
//#define NES_STATE_VERSION  0x00030000u     //v3.0版本增加全部的mapper0-4类型存档
//#define NES_STATE_VERSION  0x00040000u       //v4.0版本增加对于mapper1中三个寄存器的支持
#define NES_STATE_VERSION  0x00050000u       //v5.0版本增加对于mapper4中prg_ram_protect的保存
/* NTSC 每帧 CPU 周期数，只用来生成 frame_index（调试线索 + 以后做乒乓档排序键）
 * 注意：它不参与任何校验逻辑，写错也不会导致存档失败。 */
#define NES_CYCLES_PER_FRAME 29780LL

/* ---- mapper 状态区：容量与各家台账（唯一权威出处）---------------------------
 * reserved[16] 的语义由各 mapper 的 mapper_save/mapper_restore 定义，
 * 每家占用字节数在这里记账，并由下方 static_assert 做最后一道防线：
 *   mapper0:  0 字节（无 bank 状态，save/restore 为空函数）
 *   mapper1:  9 字节（control / shift_register / prg_bank0/1 / chr_bank0/1 prg_reg chr0_reg chr1_reg）
 *   mapper2:  1 字节（prg_bank）
 *   mapper3:  1 字节（chr_bank）
 *   mapper4: 16 字节（chr_bank[8] / prg_bank[2] / bank_select / irq / prg_ram_protect五件套）
 * 契约：任何 mapper 的 save 写入字节数必须 <= NES_MAPPER_STATE_CAP。
 * 为什么必须编译期护栏：mapper_status 是 NES_Snapshot_t 的最后一个字段，
 * 越界不是"blob_size 变了能被闸门③⑦拦住"，而是静默写穿结构体尾部之外的
 * .bss 内存，十道闸门没有任何一道拦得住它。
 * mapper4 已用满 16/16，再扩 reserved（改 reserved 长度 = 布局变更 = 必须同步 bump NES_STATE_VERSION 高位）
 */
#define NES_MAPPER_STATE_CAP 16u
typedef struct Mapper_State {
    uint8_t reserved[16];
} Mapper_State_t;

/* 护栏1：reserved 实际容量必须等于契约数字。改数组长度会让这里当场编译失败，
 * 逼你逐行核对上面的台账，而不是等运行时写穿 .bss。 */
static_assert(sizeof(Mapper_State_t) == NES_MAPPER_STATE_CAP,
              "reserved 容量变了：先核对 save.h 台账里各 mapper 的占用字节，再同步改数字");
/* 护栏2：当前最大用户（mapper4，16 字节）必须 <= 容量。
 * 给 mapper4 加字段时，把这里的 16u 改成新的实际占用，越界立刻编译失败。 */
static_assert(16u <= NES_MAPPER_STATE_CAP,
              "mapper_004 的 save 字节数超过 reserved 容量：扩 reserved 并 bump NES_STATE_VERSION");

/* ---- 文件头：28 字节字段 + 4 字节补齐 = 32，恰好是 8 的整数倍 ---------------
 * 这样紧随其后的 int64_t cpu_cycles 天然 8 字节对齐，整个快照内部零隐式 padding，
 * "内存里的 28KB" 和 "文件里的 28KB" 严格等价，整块读写才站得住。
 */
typedef struct StateHdr {
    char     magic[4];        // +0  'N''E''S''1'，肉眼可辨
    uint32_t version;         // +4  布局/语义版本，高 16 位是布局主版本
    uint32_t blob_size;       // +8  = sizeof(NES_Snapshot_t)，编译器自动生成的版本号
    uint32_t rom_hash;        // +12 header16+PRG+CHR 的 CRC32，防"张冠李戴"
    uint32_t frame_index;     // +16 存档发生在第几帧（cpu_cycles/29780），纯调试线索
    uint32_t body_crc;        // +20 只覆盖 body（见下面两个宏），不覆盖头部自己
    uint8_t  mapper_id;       // +24 存时的 mapper_num，防止档被别的卡带读走
    uint8_t  hdr_reserved[3]; // +25 显式填充，别留给编译器发挥
    uint32_t hdr_reserved1;   // +28 预留 + 把头部凑到 32 字节（当前恒 0）
} StateHdr_t;

/* ---- 整机快照 --------------------------------------------------------------
 * 内存布局即文件格式，不做任何转换。字段顺序 = 稳定程度：
 * 越"权威"的越靠前，方便以后按段做增量存档或做差分调试。
 */
typedef struct NES_Snapshot {
    StateHdr_t hdr;            // 0   .. 31   校验与身份信息
    int64_t    cpu_cycles;     // 32  ★ 全局时基：cpu_run() 的预算余数就在这里
    CPU        cpu;            //     ★ 寄存器 + 标志位 + pc/sp + dma 标志
    PPU        ppu;            //     ★ 含 $2000 影子寄存器、v/t/w、$3F00 调色板、
                               //        nametable 影子(ram[0x4000])、sprite_ram、open_bus
    APU        apu;            //     ★ 四通道全部寄存器 + 计数器；sample_buffer 已不在 APU 内
                               //        （改住在 apu.cpp:13 文件级 static），故天然不落盘，见下方护栏
    nes_joypad joypad;         //     ★ offset/mask：$4016 串行的"读到第几位"
    uint8_t    ram[0x0800];    //     ★ interal_ram：$0000-$07FF 工作 RAM 及其镜像
    uint8_t    sram[0x2000];   //     ★ save_ram：$6000-$7FFF 电池档（顺带存走，白捡）
    uint8_t    open_buss;      //     ★ bus 侧 $4016/$4017 读出的开总线上一次值
                               //        （cpu/ppu/apu 各还有一个 open_bus，三个都存才自洽；
                               //         若想彻底不存，删掉本行 + save.cpp 里 capture/apply
                               //         对应的两行即可，代价是读档后第一次 $4016 读值差一位）
    uint8_t    pad[3];         //     显式填充（保持恒 0，参与 CRC 但无语义）
    Mapper_State_t mapper_status; // 本轮为空：Mapper0 无 bank 状态，见上方说明
} NES_Snapshot_t;

/* ---- CRC 的覆盖范围：两条铁律 ----------------------------------------------
 * 铁律1：校验位不能覆盖自己。body_crc 放在头部，只从 cpu_cycles 起算，
 *        否则"算完再写进去"会让 CRC 永远自我矛盾。
 * 铁律2：范围用 offsetof 表达，绝不用 sizeof(NES_Snapshot_t)-28 这种硬编码。
 *        以后往头部插字段，硬编码会悄悄把新字段漏在校验之外，而且不报错。
 */
#define NES_STATE_PAYLOAD_OFF  ((uint32_t)offsetof(NES_Snapshot_t, cpu_cycles))
#define NES_STATE_PAYLOAD_SIZE ((uint32_t)(sizeof(NES_Snapshot_t) - NES_STATE_PAYLOAD_OFF))

/* ---- 编译期护栏（本次 sample_buffer 搬移新增）------------------------------
 * 作用：把"谁往快照里塞了大块缓冲 / 谁改动了头部长度"从运行时事故提前到编译错误。
 * ① sizeof(APU) <= 256：sample_buffer 现在是 apu.cpp:13 的文件级 static，不属于 NES 状态。
 *    当前 sizeof(APU) 按字段推算为 108；一旦有人把音频缓冲（或波形表之类）加回 APU，
 *    尺寸立刻跳到三位数百以上，这里当场编译失败，而不是等 blob_size 悄悄 +800、
 *    旧档全部 REJECT 之后再去猜"到底哪一层变了"。256 是留了裕度的上限。
 * ② offsetof(cpu_cycles) == 32：整块读写的前提是"头部恰好 32 字节、cpu_cycles 紧跟其后"。
 *    往 StateHdr 里插字段会让它变成 36，届时对齐假设、CRC 起点、"内存==文件"这三件事
 *    都得重审，所以让它在这里就炸一次，逼你显式确认。
 * 注意：static_assert 只在 C++ 里可用（.ino 就是 C++），且不参与运行、不占一个字节。 */
static_assert(sizeof(APU) <= 256,
              "APU 里疑似又长出了大块缓冲：请放回 apu.cpp 文件级 static，不要让它进存档");
static_assert(offsetof(NES_Snapshot_t, cpu_cycles) == 32,
              "头部不再是 32 字节：int64_t 对齐假设与 CRC 覆盖范围都要重新核对");

/* ---- 真机侧状态：定义都在别处，这里只是取引用 ------------------------------ */
/* 注：interal_ram / save_ram / open_buss / cart 已由上面的 bus.h 声明，
 *     下面几条是原来就有的重复声明（C++ 允许重复 extern），
 *     保留是为了让本文件即使哪天不再 include bus.h 也能独立编译。 */
extern uint8_t interal_ram[0x0800];
extern uint8_t save_ram[0x2000];
extern int64_t cpu_cycles;      // 定义在 cpu.cpp:5，cpu.h 里没有，这条必须留
extern uint8_t mapper_num;      // 定义在 .ino:81
extern nes_joypad joypadd;      // io.h 里没有 extern，这条必须留
extern APU apu;
extern CPU cpu;
extern PPU ppu;

/* I2S/Bresenham 相位三兄弟：定义在 apu.cpp:55-58（已不是 static，extern 合法）。
 * 它们属于"主机侧资源"，绝不写进存档文件；
 * 但写/读 SD 期间我们要短暂关掉 I2S（见 apu.cpp:136-141 的 SDMMC 冲突记录），
 * 所以 save.cpp 需要在关之前把它们存到局部、开之后原样还回去，
 * 让声音的"小数余数"不因为一次存档而跳变 —— 只借道，不落盘。 */
extern uint8_t  apu_audio_seg;
extern uint16_t apu_frame_n;
extern uint32_t apu_n_frac;

/* 快照本体：定义在 .ino:76（唯一一份实体，约 28KB 落在 .bss） */
extern NES_Snapshot_t nes_snapshot;

/* ---- API ------------------------------------------------------------------
 * 全部返回 int 的地方都在头文件里写清语义，调用方不需要翻 .cpp。
 */

/* 扫一遍当前 ROM 算指纹（header16 + PRG + CHR）。512KB 全扫约几 ms，
 * 所以只在进游戏时算一次并缓存，之后每次存/读只做 4 字节比较。 */
uint32_t state_rom_hash(void);

/* 载入游戏后调用：登记 ROM 路径（据此拼出该游戏唯一的存档路径）并缓存指纹。
 * 不调用它，save_game/restore_game 会直接判定"无档可存"并返回失败。 */
void state_set_rom_path(const char *rom_path);

/* 真机 -> 快照（含 memset 与 body_crc 计算）。可单独调用做自检。 */
void state_capture(void);

/* 快照 -> 真机。调用前必须已经通过全部校验闸门。 */
void state_apply(void);

/* 存档：抓快照 -> 写临时文件 -> 原子替换正式文件。已有档自动覆盖。
 * 返回 1 = 成功；0 = 失败（路径未登记 / SD 写失败），失败时真机状态毫发无损。 */
int save_game(void);

/* 读档：有档且校验全通过才恢复。
 * 返回  1 = 已恢复；0 = 没有存档（静默无事发生，游戏继续）；-1 = 有档但被拒绝（看串口）
 * 关键承诺：返回 0 / -1 时，cpu / ppu / apu / ram 一个字节都没被改动。 */
int restore_game(void);
