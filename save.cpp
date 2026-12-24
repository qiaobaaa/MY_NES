/* =============================================================================
 * save.cpp —— 存档（save state）实现
 * -----------------------------------------------------------------------------
 * 本文件所有改动都只围绕"存档"这一件事，不触碰模拟器任何一条执行路径。
 * 唯一与外部世界的两处握手：
 *   ① state_set_rom_path() —— 由 .ino 的 loadNESGame() 在进游戏时调用一次；
 *   ② save_game()/restore_game() —— 由 .ino 的 emu_run_frame() 帧提交处按热键调用。
 *
 * 设计母题仍是本项目贯穿始终的"分数累加/进位"：
 * Bresenham 用 rem 把 113.333 拆成 113/113/114，
 * 这里用 rom_hash/body_crc 把"文件坏没坏"这个连续的不确定量，
 * 离散成"通过/拒绝"两个确定结果 —— 都是把误差压进一个可检查的余数里。
 * ============================================================================= */
#include <stdio.h>
#include <string.h>
#include <SD_MMC.h>
#include "save.h"

/* -----------------------------------------------------------------------------
 * 开关：写/读 SD 期间是否临时关闭 I2S。
 * 为什么默认开：apu.cpp:136-141 记录过 —— SDMMC 与 I2S 同走 GDMA、同一电源轨，
 * 大 DMA 读盘与 I2S 位时钟同时活跃时曾观测到 sdmmc_send_cmd 0x109(超时) 乃至栈损坏。
 * 存档要一次性搬 28KB，正属于"大 DMA"，所以给它让路。
 * 代价：I2S 重启需要十几毫秒，屏幕会停一帧、声音会断一小截（Bresenham 相位已保住，
 *       所以只是静音一小段，不会跑调）。若想关掉这个保护，把本行改成 0。
 * -------------------------------------------------------------------------- */
#define SAVE_MUTE_I2S_FOR_SD 1

/* ---- 本模块私有状态（static：只此一份，外部不可见，避免和 .ino 撞名）-------- */
static char     s_rom_path[NES_STATE_PATH_MAX];   // 当前 ROM 全路径，空=尚未进游戏
static char     s_slot_path[NES_STATE_PATH_MAX + 16]; // 该游戏的存档路径
static uint32_t s_rom_hash;                       // 进游戏时算一次的 ROM 指纹缓存

/* =============================================================================
 * CRC-32（以太网/PNG/zlib 那个标准变体）
 * -----------------------------------------------------------------------------
 * 为什么是 CRC-32 而不是别的：
 *   sum/xor 校验 —— 检不出"两个字节互换位置"，也检不出"+1 和 -1 相互抵消"，
 *                而"写一半"和"字段错位"恰恰是最可能出错的两种情况，禁用；
 *   Adler-32    —— 尾部权重退化，几十 KB 的长数据上漏检率明显高于 CRC；
 *   FNV-1a      —— 速度快但不是正解码（对突发错误无保证）；
 *   CRC-32      —— 检出全部 1 位/2 位错误、全部长度 ≤32 位的突发错误，
 *                  随机数据被篡改的漏检率 2^-32，对"防坏档"足够。
 * 实现选择：这里用"逐位、无查表"版本。
 *   好处是不占 1KB .rodata 查表，28KB 数据 = 28×1024×8 ≈ 23 万次内层循环，
 *   在 ESP32-P4 上约 2ms，相对 SD 写 28KB 的耗时可以忽略；
 *   如果以后要做"乒乓双档 + 每帧校验"这类高频场景，再换 256 项查表版。
 * 多项式写成 0xEDB88320（0x04C11DB7 的位反转）：因为本实现按"低位先进"移位，
 *   与标准 CRC-32 的反射输入/输出等价。
 * 约定：调用方负责 init=0xFFFFFFFF 与 xorout=0xFFFFFFFF。
 *   这两个"非零常数"不是仪式：如果 init 和 xorout 都取 0，那么"一整块全零的负载"
 *   算出来的 CRC 恰好是 0，就和"忘了算 CRC"这个状态撞车了 —— 恰恰是我们最想抓的 bug。
 * ========================================================================== */
static uint32_t state_crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
    while (n--) {
        crc ^= *p++;
        for (uint8_t k = 0; k < 8; k++) {
            /* 条件异或的无分支写法：(crc & 1) 取出来取反再当掩码用，
             * 省掉一个分支，让 CRC 这种纯数据通路不被流水线预测打断。
             * 与 `if (crc & 1) crc = (crc>>1)^POLY; else crc >>= 1;` 完全等价。 */
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
        }
    }
    return crc;
}

/* ---- 把真机的 CRC 惯例收敛成一个小包装，避免两处 init/xorout 写歪 ----------- */
static uint32_t state_crc32_buf(const uint8_t *p, uint32_t n)
{
    return state_crc32(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

/* =============================================================================
 * ROM 指纹：header[16] + PRG ROM + CHR ROM 的 CRC32
 * -----------------------------------------------------------------------------
 * 为什么不用文件名当身份：文件名会被复制、改名、下载成 rom (1).nes；
 * 而 ROM 内容指纹一旦不同，就说明"这是另一个游戏"，档绝不能互认。
 * chr_rom 可能为 NULL（CHR RAM 卡带，Mapper2/MMC3 常见）→ 必须判空，
 * 否则这里就直接把整机撂在 Store/Load 指令上了。
 * prg_rom_size 用 cart 里记的字节数，不用 sizeof（那是指针的大小，永远 4）。
 * ========================================================================== */
uint32_t state_rom_hash(void)
{
    uint32_t crc = 0xFFFFFFFFu;

    crc = state_crc32(crc, cart.header, 16);
    if (cart.prg_rom != NULL && cart.prg_rom_size > 0) {
        crc = state_crc32(crc, cart.prg_rom, (uint32_t)cart.prg_rom_size);
    }
    if (cart.chr_rom != NULL && cart.chr_rom_size > 0) {
        crc = state_crc32(crc, cart.chr_rom, (uint32_t)cart.chr_rom_size);
    }
    return crc ^ 0xFFFFFFFFu;
}

/* =============================================================================
 * 进游戏时登记 ROM 身份（.ino 的 loadNESGame 里调用，每次只跑一次）
 * ========================================================================== */
void state_set_rom_path(const char *rom_path)
{
    if (rom_path == NULL) {
        s_rom_path[0] = '\0';
        s_slot_path[0] = '\0';
        s_rom_hash = 0;
        printf("[state] rom path = NULL, save/restore disabled\n");
        return;
    }

    snprintf(s_rom_path, sizeof(s_rom_path), "%s", rom_path);
    snprintf(s_slot_path, sizeof(s_slot_path), "%s%s", rom_path, NES_STATE_SUFFIX);
    s_rom_hash = state_rom_hash();

    printf("[state] rom  = %s\n", s_rom_path);
    printf("[state] slot = %s  hash=%08X  blob=%u bytes\n",
           s_slot_path, (unsigned)s_rom_hash, (unsigned)sizeof(NES_Snapshot_t));
}

/* =============================================================================
 * I2S 让路：关之前把 Bresenham 相位寄存在局部，开之后原样还回去
 * -----------------------------------------------------------------------------
 * apu_audio_deinit()(apu.cpp:141) 会把 apu_audio_seg / apu_frame_n / apu_n_frac
 * 复位成初值。这三个量是"每帧 798/799 个样本"的进位余数，属于主机侧资源，
 * 不写进存档文件；但如果不在这里保一下，每存一次档音频节拍就归一次零，
 * 表现为"存个档声音就飘了"。寄存-归还，让它们只跨过一次 I2S 重启，不跨存档。
 * ========================================================================== */
#if SAVE_MUTE_I2S_FOR_SD
static uint8_t  s_keep_seg;
static uint16_t s_keep_n;
static uint32_t s_keep_frac;

static void state_audio_quiet(void)
{
    s_keep_seg  = apu_audio_seg;
    s_keep_n    = apu_frame_n;
    s_keep_frac = apu_n_frac;
    apu_audio_deinit();
}

static void state_audio_resume(void)
{
    apu_audio_init();
    apu_audio_seg  = s_keep_seg;
    apu_frame_n    = s_keep_n;
    apu_n_frac     = s_keep_frac;
}
#endif

/* =============================================================================
 * capture：真机 -> 快照
 * -----------------------------------------------------------------------------
 * 逐字段赋值而不用一次大 memcpy 拼，是为了让"存了什么"在代码里逐条可见 ——
 * 存档最难查的 bug 永远是"某个字段忘了存"，而不是"存得太慢"。
 * 结构体赋值(=)优先于 memcpy：编译器按 sizeof 自动展开，
 * 从根上消灭"dest 写错"和"sizeof 写错"两类事故。
 * 数组成员（ram/sram）不能用 =，只能用 memcpy，且长度写 sizeof 目标数组。
 * ========================================================================== */
void state_capture(void)
{
    /* ⚠ 这一行 memset 是 CRC 自检的 prerequisites，不是可有可无的洁癖：
     *   结构体里的填充字节(padding)内容是未定义的（这里是上一帧的屏幕数据残留）。
     *   不清零的话，"capture 两次比对"或"读回来的 CRC 与重算的 CRC"会因为
     *   padding 不同而对不上，制造永远查不出来的假阳性。 */
    memset(&nes_snapshot, 0, sizeof(NES_Snapshot_t));

    /* ---- 头部：身份与校验 ---- */
    memcpy(nes_snapshot.hdr.magic, NES_STATE_MAGIC, 4);          // 4 字节字面量，不含 '\0'
    nes_snapshot.hdr.version     = NES_STATE_VERSION;
    nes_snapshot.hdr.blob_size   = (uint32_t)sizeof(NES_Snapshot_t);  // 编译器自动填的"版本号"
    nes_snapshot.hdr.mapper_id   = mapper_num;
    nes_snapshot.hdr.frame_index = (uint32_t)(cpu_cycles / NES_CYCLES_PER_FRAME);
    nes_snapshot.hdr.rom_hash    = s_rom_hash;
    /* hdr_reserved[3] / hdr_reserved1 / pad[3] / mapper_status 已由 memset 归零 */

    /* ---- 权威状态：整机 ---- */
    nes_snapshot.cpu_cycles = cpu_cycles;   // ★时基：cpu_run() 的"还欠多少周期"就在这里
    nes_snapshot.cpu        = cpu;          // 结构体整体赋值（POD，无指针，合法）
    nes_snapshot.ppu        = ppu;          // 含 v/t/w、$2000/$2001 影子、$3F00 调色板、nametable 影子
    nes_snapshot.apu        = apu;          // 含四个通道全部寄存器、长度计数器、frame counter
    nes_snapshot.joypad     = joypadd;      // $4016 串行移位读到第几位(offset)也要存
    memcpy(nes_snapshot.ram,  interal_ram, sizeof(nes_snapshot.ram));    // 2KB 工作 RAM
    memcpy(nes_snapshot.sram, save_ram,    sizeof(nes_snapshot.sram));   // 8KB 电池档
    nes_snapshot.open_buss  = open_buss;    // bus 侧开总线值（不想存就删本行+头部字段）

    //保存每个mapper类型自己的类型，具体解析在每个mapper类型种
    cart.mapper->mapper_save(cart.mapper, nes_snapshot.mapper_status.reserved);
    /* I2S/Bresenham 相位（apu_audio_seg / apu_frame_n / apu_n_frac）**有意不存**：
     * 它们描述的是"ESP32 的 I2S 外设此刻播到第几个样本"，不是 NES 的状态。
     * 换一块板子、换一个采样率，这个数毫无意义；存进文件只会让校验自己打自己脸。
     *
     * 混音缓冲 sample_buffer 同理不存，而且它现在**连结构体都不在**：已从 APU 移到
     * apu.cpp:13 的文件级 static，所以上面 `nes_snapshot.apu = apu;` 根本看不见它，
     * capture/apply 两侧一行都不用改（这正是用结构体赋值而不是 memcpy+手写长度的红利）。
     * 副作用是 sizeof(APU) 约 908 -> 108，整个 NES_Snapshot_t 缩小 800 字节，
     * 于是 save.h 的 NES_STATE_VERSION 高 16 位同步 0x00010000 -> 0x00020000；
     * 旧档会被闸门③(文件长度)、⑥(version)、⑦(blob_size) 三道一起拒收，
     * 磁盘上那些 28KB 的 v1 档读不出来，需要的话手动删掉即可。 */

    /* ---- 最后一步才算 CRC：见 save.h 里"铁律1" ---- */
    nes_snapshot.hdr.body_crc = state_crc32_buf(
        (const uint8_t *)&nes_snapshot + NES_STATE_PAYLOAD_OFF,
        NES_STATE_PAYLOAD_SIZE);
}

/* =============================================================================
 * apply：快照 -> 真机（capture 的镜像，顺序反着读一遍即可）
 * -----------------------------------------------------------------------------
 * 调用它之前，调用方必须已经跑完所有校验闸门；
 * 函数本身不做任何校验，职责单一，好审也好测。
 * Mapper0 是恒等映射，所以恢复 bank 指针这一步本轮无需实现；
 * 换 MMC1/MMC3 时，这里要补一句"用 mapper_status 重建各 mapper 的 bank 指针"。
 * ========================================================================== */
void state_apply(void)
{
    cpu_cycles        = nes_snapshot.cpu_cycles;
    cpu               = nes_snapshot.cpu;
    ppu               = nes_snapshot.ppu;
    apu               = nes_snapshot.apu;
    joypadd           = nes_snapshot.joypad;
    memcpy(interal_ram, nes_snapshot.ram,  sizeof(nes_snapshot.ram));
    memcpy(save_ram,    nes_snapshot.sram, sizeof(nes_snapshot.sram));
    open_buss         = nes_snapshot.open_buss;

    cart.mapper->mapper_restore(cart.mapper, nes_snapshot.mapper_status.reserved);
    /* 不需要（也不应该）动的东西：
     *   ppu_init()/cpu_init() 一律不调用 —— 那是复位，不是恢复；
     *   palette / screen[] 属于派生状态，下一帧渲染时自然重建；
     *   cart.mapper 里的函数指针和 bank 指针属于主机侧资源，从不来自文件。 */
}

/* =============================================================================
 * save_game：抓快照 -> 写临时文件 -> 原子替换
 * -----------------------------------------------------------------------------
 * 为什么要 tmp + remove + rename 三步，而不是直接 open(正式名) 覆写：
 *   覆写途中掉电/卡被拔，留下的就是一个半新半旧的 28KB —— 比没档还糟，
 *   因为它"看起来是档"。rename 在 LittleFS 里只是改目录项，是元数据操作，
 *   不会拷数据，因此是原子的：要么看见旧档，要么看见完整新档，绝无中间态。
 *
 * 说明：本工程 Arduino ESP32 3.x 的 FILE_WRITE 定义为 "w"，open 时会截断已有
 *   文件；fs::File 类本身没有 truncate() 成员函数，所以不要调用 f.truncate(0)。
 *   前面还会先删除同名 tmp，写完后 close，再 remove 旧档并 rename 原子替换。
 * ========================================================================== */
int save_game(void)
{
    char tmp[NES_STATE_PATH_MAX + 16];

    if (s_slot_path[0] == '\0') {
        printf("[state] save skipped: no rom registered\n");
        return 0;
    }

    /* 1) 冻结整机（此刻 CPU/PPU/APU 同时停在帧边界，状态自洽） */
    state_capture();

    snprintf(tmp, sizeof(tmp), "%s.tmp", s_slot_path);

#if SAVE_MUTE_I2S_FOR_SD
    state_audio_quiet();
#endif

    int ok = 0;
    do {
        /* 2) 清掉上次可能残留的临时文件（掉电遗留） */
        if (SD_MMC.exists(tmp) && !SD_MMC.remove(tmp)) {
            printf("[state] remove tmp failed: %s\n", tmp);
            break;
        }

        /* 3) 写临时文件 */
        File f = SD_MMC.open(tmp, FILE_WRITE);
        if (!f) {
            printf("[state] open for write failed: %s\n", tmp);
            break;
        }

        size_t w = f.write((const uint8_t *)&nes_snapshot, sizeof(NES_Snapshot_t));
        if (w != sizeof(NES_Snapshot_t)) {
            printf("[state] short write: %u / %u\n",
                   (unsigned)w, (unsigned)sizeof(NES_Snapshot_t));
            f.close();
            break;
        }
        f.close();   /* close 才会把 LittleFS 的缓存真正刷进卡 */

        /* 4) 原子替换：先删旧档，再把 tmp 改名上位 */
        /*
        if (SD_MMC.exists(s_slot_path) && !SD_MMC.remove(s_slot_path)) {
            printf("[state] remove old save failed: %s\n", s_slot_path);
            break;
        }
        if (!SD_MMC.rename(tmp, s_slot_path)) {
            printf("[state] rename failed: %s -> %s\n", tmp, s_slot_path);
            break;
        }
        */
        /* 4) 安全替换：备份旧档 -> tmp上位 -> 清理备份 */
        char bak[NES_STATE_PATH_MAX + 16];
        snprintf(bak, sizeof(bak), "%s.bak", s_slot_path);

        // 4.1 先把旧档改名成备份（旧档始终有退路）
        if (SD_MMC.exists(s_slot_path)) {
            SD_MMC.remove(bak); // 清理上一次残留的bak
            if (!SD_MMC.rename(s_slot_path, bak)) {
                printf("[state] backup old save failed: %s\n", s_slot_path);
                break;
            }
        }

        // 4.2 临时文件上位为正式存档
        if (!SD_MMC.rename(tmp, s_slot_path)) {
            printf("[state] rename failed: %s -> %s, try rollback\n", tmp, s_slot_path);
            // 回滚：把备份改回正式名
            if (SD_MMC.exists(bak)) {
                SD_MMC.rename(bak, s_slot_path);
            }
            break;
        }

        // 4.3 清理备份（失败不影响结果）
        SD_MMC.remove(bak);

        ok = 1;
    } while (0);

#if SAVE_MUTE_I2S_FOR_SD
    state_audio_resume();
#endif

    printf("[state] save %s (frame %u, crc %08X)\n",
           ok ? "OK" : "FAIL",
           (unsigned)nes_snapshot.hdr.frame_index,
           (unsigned)nes_snapshot.hdr.body_crc);
    return ok;
}

/* =============================================================================
 * restore_game：十道闸门，由廉价到昂贵，任何一道不过就地返回，绝不动真机
 * -----------------------------------------------------------------------------
 * 这份清单的顺序就是"风险优先级"：
 *   ① 版本漂移（改了结构体还拿旧档跑）—— 最常见，也最致命，排在最前；
 *   ② 张冠李戴（A 游戏的档套到 B 游戏）—— 次常见，rom_hash 拦；
 *   ③ 写一半（掉电/拔卡）—— size 与 CRC 拦；
 *   ④ 介质位翻转 —— CRC 兜底。
 * 为什么"失败绝不动 cpu/ppu"是硬承诺：
 *   读档失败的正当预期是"没事发生，游戏继续"，
 *   而不是"把一个坏档的一半状态灌进正在跑的机器里，然后三帧后死机"。
 *   所以流程是：读进 nes_snapshot（快照区，随便脏）→ 全部校验 → 才 state_apply()。
 * ========================================================================== */
int restore_game(void)
{
    if (s_slot_path[0] == '\0') {
        return 0;                       // 没登记 ROM：等同于"没有存档"
    }

    char bak[NES_STATE_PATH_MAX + 16];
    snprintf(bak, sizeof(bak), "%s.bak", s_slot_path);

    bool sav_flag = SD_MMC.exists(s_slot_path);
    bool bak_flag = SD_MMC.exists(bak);
    if (!sav_flag && !bak_flag) {
        return 0;                       // ★用户要的"没档就无事发生"，这里静默返回
    }

    bool use_bak = !sav_flag;   // 只有 SAV 不存在时才用 BAK

#if SAVE_MUTE_I2S_FOR_SD
    state_audio_quiet();
#endif

    int ret = -1;
    File f = use_bak ? SD_MMC.open(bak, FILE_READ) : SD_MMC.open(s_slot_path, FILE_READ);
    do {
        if (!f) {
            printf("[state] open for read failed: %s\n", use_bak ? bak : s_slot_path);
            break;
        }

        /* 闸门③ 长度：读文件之前就能判，最便宜的一刀。
         * sizeof 是编译期常量，文件长度是运行期事实，二者必须严格相等 ——
         * 差一个字节都说明"这个档和当前程序不是同一个布局"。 */
        if ((uint32_t)f.size() != (uint32_t)sizeof(NES_Snapshot_t)) {
            printf("[state] REJECT size: file=%u expect=%u\n",
                   (unsigned)f.size(), (unsigned)sizeof(NES_Snapshot_t));
            break;
        }

        /* 闸门④ 读满额：read 返回实际字节数，短读说明文件/卡异常 */
        int rd = f.read((uint8_t *)&nes_snapshot, sizeof(NES_Snapshot_t));
        if (rd != (int)sizeof(NES_Snapshot_t)) {
            printf("[state] REJECT read: got %d / %u\n",
                   rd, (unsigned)sizeof(NES_Snapshot_t));
            break;
        }
        f.close();

        /* 闸门⑤ magic：是不是我们的档（不是随便一个 28KB 文件） */
        if (memcmp(nes_snapshot.hdr.magic, NES_STATE_MAGIC, 4) != 0) {
            printf("[state] REJECT magic\n");
            break;
        }

        /* 闸门⑥ version：布局对不对（高 16 位对不上就是结构体改过了） */
        if (nes_snapshot.hdr.version != NES_STATE_VERSION) {
            printf("[state] REJECT version: file=%08X expect=%08X\n",
                   (unsigned)nes_snapshot.hdr.version, (unsigned)NES_STATE_VERSION);
            break;
        }

        /* 闸门⑦ blob_size：和 size() 互为印证。
         * 看着冗余（size 已经查过一遍），但它是"头部自述"与"文件系统事实"的交叉验证，
         * 专治"头部被覆盖但长度没变"这种 CRC 也懒得抓的结构性错位。 */
        if (nes_snapshot.hdr.blob_size != (uint32_t)sizeof(NES_Snapshot_t)) {
            printf("[state] REJECT blob_size: hdr=%u expect=%u\n",
                   (unsigned)nes_snapshot.hdr.blob_size,
                   (unsigned)sizeof(NES_Snapshot_t));
            break;
        }

        /* 闸门⑩(实现在前，因为只要 1 字节比较) mapper：别拿 A 卡的档喂 B 卡 */
        if (nes_snapshot.hdr.mapper_id != mapper_num) {
            printf("[state] REJECT mapper: file=%u now=%u\n",
                   (unsigned)nes_snapshot.hdr.mapper_id, (unsigned)mapper_num);
            break;
        }

        /* 闸门⑧ rom_hash：确认这个档确实是为当前这颗 ROM 存的 */
        if (nes_snapshot.hdr.rom_hash != s_rom_hash) {
            printf("[state] REJECT rom_hash: file=%08X now=%08X\n",
                   (unsigned)nes_snapshot.hdr.rom_hash, (unsigned)s_rom_hash);
            break;
        }

        /* 闸门⑨ body_crc：最贵的一道（要扫 28KB），所以排在最后 */
        uint32_t crc = state_crc32_buf(
            (const uint8_t *)&nes_snapshot + NES_STATE_PAYLOAD_OFF,
            NES_STATE_PAYLOAD_SIZE);
        if (crc != nes_snapshot.hdr.body_crc) {
            printf("[state] REJECT crc: calc=%08X file=%08X\n",
                   (unsigned)crc, (unsigned)nes_snapshot.hdr.body_crc);
            break;
        }

        /* ---- 十道闸门全过，此刻才允许碰真机 ---- */
        state_apply();
        ret = 1;
    } while (0);

    if(ret == 1 && use_bak){
        if (!SD_MMC.rename(bak, s_slot_path)) {
            printf("[state] restore from backup OK, but promote failed\n");
        }
    }
    if (f) f.close();

#if SAVE_MUTE_I2S_FOR_SD
    state_audio_resume();
#endif

    /* 注意：被拒绝时不要再打印 frame_index —— 那一刻 nes_snapshot 里装的是一段
     * 已被判定为不可信的数据，把它的"第几帧"印出来只会把读的人带偏。 */
    if (ret == 1) {
        printf("[state] restore OK (frame %u)\n",
               (unsigned)nes_snapshot.hdr.frame_index);
    } else if (ret < 0) {
        printf("[state] restore REJECTED, emulator state untouched\n");
    }
    return ret;
}
