/*
 * ESP32-P4 NES Emulator Launcher (Non-blocking State Machine)
 * 请将此代码保存为 .ino 或 .cpp 文件
 */

#ifndef CURRENT_SCREEN
#define CURRENT_SCREEN SCREEN_2_8_DSI_TOUCH_A
//#define CURRENT_SCREEN SCREEN_28_1_DSI_NOTOUCH_A
#endif

#include <Arduino_GFX_Library.h>
#include <U8g2lib.h>
#include <SD_MMC.h>

#include "apu.h"
#include "cpu.h"
#include "ppu.h"
#include "bus.h"
#include "save.h"
#include "mapper_type.h"
/*
#include "mapper.h"
#include "mapper_000.h"
#include "mapper_001.h"
#include "mapper_002.h"
#include "mapper_003.h"
#include "mapper_004.h"
*/
#include "cartridge.h"
#include "io.h"
// =============================================================================
// 显示初始化
// =============================================================================
//#include "displays_config.h"

Arduino_ESP32DSIPanel *dsipanel = new Arduino_ESP32DSIPanel(
  display_cfg.hsync_pulse_width, display_cfg.hsync_back_porch, display_cfg.hsync_front_porch,
  display_cfg.vsync_pulse_width, display_cfg.vsync_back_porch, display_cfg.vsync_front_porch,
  display_cfg.prefer_speed,
  display_cfg.lane_bit_rate);   // 预设 1000 Mbps，见 displays_config.h
Arduino_DSI_Display *gfx = new Arduino_DSI_Display(
  display_cfg.width, display_cfg.height, dsipanel, 1, true, -1, display_cfg.init_cmds, display_cfg.init_cmds_size);

// =============================================================================
// 配置参数
// =============================================================================
//#define MAX_GAMES 1000
#define MAX_GAMES 1000
#define GAMES_PER_PAGE 10
#define MAX_RECURSION_DEPTH 2

#define KEY_A 16
#define KEY_B 17
#define KEY_SELECT 18
#define KEY_START 19
#define KEY_UP 20
#define KEY_DOWN 21
#define KEY_LEFT 22
#define KEY_RIGHT 23

#define KEY_SAVE 12
#define KEY_RESTORE 11

enum Button { NONE,
              UP,
              DOWN,
              LEFT,
              RIGHT,
              START,
              EXIT };
enum SystemState { STATE_FILE_LIST,
                   STATE_GAME_RUNNING };

struct GameInfo {
  String fullPath;
  String displayName;
};

APU apu;
CPU cpu;
PPU ppu;
NES_Snapshot_t nes_snapshot;
Cartridge cart;
nes_joypad joypadd;
uint16_t screen[256 * 240];
bool chr_rom_flag;
uint8_t mapper_num;
// =============================================================================
// 全局变量
// =============================================================================
GameInfo gameList[MAX_GAMES];
int totalGames = 0;
int currentPage = 0;
int selectedIndex = 0;
int currentDepth = 0;
SystemState currentState = STATE_FILE_LIST;

Button lastBtn = NONE;
unsigned long keyPressStart = 0;
unsigned long lastRepeatTime = 0;
const unsigned long KEY_DEBOUNCE = 30;
const unsigned long KEY_FIRST_DELAY = 400;
const unsigned long KEY_REPEAT_INTERVAL = 150;

bool pageChanged = true;
int oldArrowX = 0;
int oldArrowY = 0;
#define LINE_H 20
#define LIST_START_X 16
#define LIST_START_Y 16

uint32_t count;
uint32_t m_time;

/*
uint16_t screen_big[512*120];

#define SRC_W      256
#define SRC_H      242
#define DST_W      512
#define BLOCK_H    120


// src: 源 256*242
// block_dst: 小块缓存，DST_W * BLOCK_H
// dst_start_y: 这块在大图(512x480)上的起始y
static inline void screen_scale_nearest_block(const uint16_t *src, uint16_t *block_dst, int dst_start_y)
{
    int dy_end = dst_start_y + BLOCK_H;

    for (int dy = dst_start_y; dy < dy_end; dy++)
    {
        int sy = (dy * 121) / 240;
        if (sy >= SRC_H)
            sy = SRC_H - 1;

        const uint16_t *src_row = src + sy * SRC_W;
        uint16_t *out_row = block_dst + (dy - dst_start_y) * DST_W;

        for (int dx = 0; dx < DST_W; dx += 2)
        {
            uint16_t pix = src_row[dx >> 1];
            out_row[dx]     = pix;
            out_row[dx + 1] = pix;
        }
    }
}
*/
// =============================================================================
// 前置声明
// =============================================================================
void drawUI();
void freeGameMemory();
void initEmulator();
void emu_run_frame();

// =============================================================================
// 扫描 SD 卡目录
// =============================================================================
void scanDirectory(File dir) {
  if (currentDepth > MAX_RECURSION_DEPTH) return;
  while (true) {
    File entry = dir.openNextFile();
    if (!entry) break;
    if (entry.isDirectory()) {
      currentDepth++;
      scanDirectory(entry);
      currentDepth--;
    } else {
      String name = entry.name();
      if ((name.endsWith(".nes") || name.endsWith(".NES")) && totalGames < MAX_GAMES) {
        gameList[totalGames].fullPath = entry.path();
        gameList[totalGames].displayName = name;
        totalGames++;
      }
    }
    entry.close();
  }
}

// =============================================================================
// 游戏加载与内存释放
// =============================================================================
// 整块读满 len 字节；出错(返回<=0)时回到断点重试，最多 tries 次。
// SD 的 0x109 超时/CRC 错误常是瞬时的：整文件推倒重来既慢又容易再次撞墙，
// 已读到的数据是好的，seek 回断点续读，失败概率指数下降。返回 1 成功 / 0 失败。
static bool readRomFull(File &f, uint8_t *buf, size_t len, int tries = 3) {
  size_t done = 0;
  while (done < len) {
    int n = f.read(buf + done, len - done);
    if (n > 0) {
      done += (size_t)n;
      continue;
    }
    if (--tries <= 0) {
      return false;
    }
    Serial.printf("[SD] read stall %u/%u, retry left %d\n",
                  (unsigned)done, (unsigned)len, tries);
    if (!f.seek(done)) {
      return false;
    }
    delay(5);  // 给 SD 主机控制器一点恢复时间
  }
  return true;
}

/*
0: 文件打开失败
1: 非法ROM，头部读取十六字节失败或者前四字节不是N E S 1A
2: mapper类型不支持
3: mapper创建失败
4: prg申请psram失败
5: prg从sd卡加载psram失败
6: chr申请psram失败
7: chr从sd卡加载psram失败
8: prg大小为0，异常游戏
*/
void print_gfx_error(uint8_t types)
{
  gfx->fillRect(100, 196, 220, 42, RGB565_BLACK);
  gfx->setCursor(100, 210);
  char str[46];
  switch (types)
  {
  case 0:
    gfx->print("Open file failed, please check.");
    break;
  case 1:
    gfx->print("ROM is an illegal ROM, please check.");
    break;
  case 2:
    //snprintf(str, sizeof(str), "Mapper type not supported,id = %u", mapper_num);
    gfx->print("Mapper type not supported");
    gfx->setCursor(100, 226);
    snprintf(str, sizeof(str), "Mapperid = %u", mapper_num);
    gfx->print(str);
    break;
  case 3:
    snprintf(str, sizeof(str), "Mapper creation failed,id = %u", mapper_num);
    gfx->print(str);
    break;
  case 4:
    gfx->print("PRG allocate PSRAM error.");
    break;
  case 5:
    gfx->print("PRG failed to load from SD card to PSRAM.");
    break;
  case 6:
    gfx->print("CHR allocate PSRAM error.");
    break;
  case 7:
    gfx->print("CHR failed to load from SD card to PSRAM.");
    break;
  case 8:
    gfx->print("PRG size is 0, abnormal game ROM.");
    break;
  default:
    break;
  }
}

void freeGameMemory() {
  if (cart.prg_rom) {
    heap_caps_free(cart.prg_rom);
    cart.prg_rom = nullptr;
  }
  if (cart.chr_rom) {
    heap_caps_free(cart.chr_rom);
    cart.chr_rom = nullptr;
  }
  /*
  switch (mapper_num) {
      case 0:
        mapper_000_destroy((Mapper000*)cart.mapper);
        break;
      case 1:
        mapper_001_destroy((Mapper001*)cart.mapper);
        break;
      case 2:
        mapper_002_destroy((Mapper002*)cart.mapper);
        break;
      case 3:
        mapper_003_destroy((Mapper003*)cart.mapper);
        break;
      case 4:
        mapper_004_destroy((Mapper004*)cart.mapper);
        break;
      default:
        break;
    }
  */
}

void loadNESGame(String filePath) {
  Serial.printf("\n[System] Loading: %s\n", filePath.c_str());

  freeGameMemory();  // 加载前先清理旧内存

  File romFile = SD_MMC.open(filePath, FILE_READ);

  if (!romFile) {
    printf("\n打开 %s 失败！检查文件名大小写，文件放在SD根目录", filePath.c_str());
    print_gfx_error(0);
    return;
  } else {
    printf("\n==== super.nes 前16字节(iNES Header) ====\n");
    //uint8_t buf[16];
    size_t readLen;  //= romFile.read(buf, 16); //最多读16字节

    readLen = romFile.read(cart.header, 16);  //最多读16字节

    if (memcmp(cart.header, "NES\x1A", 4) != 0 || readLen != 16)
    {
      romFile.close();
      printf("The INES header is not 'N E S 1A', this is an illegal ROM, please check.\n");
      print_gfx_error(1);
      return;
    }

    for (size_t i = 0; i < readLen; i++) {
      printf("position = %u,  %02X ", (unsigned)i, cart.header[i]);
    }
    printf("\n==========================================\n");

    uint8_t flag_6 = cart.header[6];
    uint8_t mirror = flag_6 & 0x01;
    uint8_t flag_7 = cart.header[7];
    mapper_num = (flag_7 & 0xF0) | ((flag_6 >> 4) & 0x0F);
    
    if (!mapper_is_supported(mapper_num))
    {
      romFile.close();
      printf("This type of mapper is not currently supported, mapper_id = %u\n", mapper_num);
      print_gfx_error(2);
      return;
    }
    
    
   //  printf("prg_banks = %d, chr_banks = %d, mirror = %d, mapper_num = %d\n", cart.prg_banks, cart.chr_banks, mirror, mapper_num);
   // printf("\n==========================================");
   // delay(100000);

    cart.prg_banks = cart.header[4];
    cart.chr_banks = cart.header[5];

    if (cart.prg_banks == 0)
    {
      romFile.close();
      printf("PRG size is 0, abnormal game ROM\n");
      print_gfx_error(8);
      return;
    }
    
    cart.prg_rom_size = cart.header[4] * 16 * 1024;
    cart.chr_rom_size = cart.header[5] * 8 * 1024;

    chr_rom_flag = !!cart.chr_rom_size;  //高效，常用于追求极致简洁的底层开发。

    printf("prg_banks = %d, chr_banks = %d, mirror = %d, mapper_num = %d\n", cart.prg_banks, cart.chr_banks, mirror, mapper_num);
    printf("prg_rom_size = %d, chr_rom_size = %d\n", cart.prg_rom_size, cart.chr_rom_size);
    printf("\n==========================================\n");
    //delay(100000);

    if (cart.prg_rom_size != 0) {
      cart.prg_rom = (uint8_t *)heap_caps_malloc(cart.prg_rom_size, MALLOC_CAP_SPIRAM);
      if (cart.prg_rom == NULL /*|| cart.chr_rom == NULL*/) {
        printf("ERR_MEMORY_ALLOCATE_is null  %d  %d\n", cart.prg_rom_size, cart.chr_rom_size);
        freeGameMemory();
        romFile.close();
        print_gfx_error(4);
        return;
      }
      //装入PRG ROM（断点续读重试版，见 readRomFull）
      if (!readRomFull(romFile, cart.prg_rom, cart.prg_rom_size)) {
        printf("ERR_PRG_ROM_LOAD_FAILED\n");
        freeGameMemory();
        romFile.close();
        print_gfx_error(5);
        return;
      }
    }

    if (cart.chr_rom_size != 0) {
      cart.chr_rom = (uint8_t *)heap_caps_malloc(cart.chr_rom_size, MALLOC_CAP_SPIRAM);
      //检查空指针
      if (cart.chr_rom == NULL) {
        printf("ERR_MEMORY_ALLOCATE_is null  %d  %d\n", cart.prg_rom_size, cart.chr_rom_size);
        freeGameMemory();
        romFile.close();
        print_gfx_error(6);
        return;
      }
      if (!readRomFull(romFile, cart.chr_rom, cart.chr_rom_size)) {
        printf("ERR_CHR_ROM_LOAD_FAILED\n");
        freeGameMemory();
        romFile.close();
        print_gfx_error(7);
        return;
      }
    }

    switch (mapper_num) {
      case 0:
        cart.mapper = (Mapper *)mapper_000_create(&cart, cart.header[4], cart.header[5]);
        break;
      case 1:
        cart.mapper = (Mapper *)mapper_001_create(&cart, cart.header[4], cart.header[5]);
        break;
      case 2:
        cart.mapper = (Mapper *)mapper_002_create(&cart, cart.header[4], cart.header[5]);
        break;
      case 3:
        cart.mapper = (Mapper *)mapper_003_create(&cart, cart.header[4], cart.header[5]);
        break;
      case 4:
        cart.mapper = (Mapper *)mapper_004_create(&cart, cart.header[4], cart.header[5]);
        break;
      default:
        cart.mapper = NULL;
        break;
    }
  }
  
  if (cart.mapper == NULL)
  {
    freeGameMemory();
    romFile.close();
    printf("Mapper creation failed, mapper_id = %u\n", mapper_num);
    print_gfx_error(3);
    return;
  }
  
  //printf("prg_rom_size = %p, chr_rom_size = %p   %p %p\n", cart.chr_rom, cart.chr_rom + 10*0x400, cart.chr_rom + 11*0x400, cart.chr_rom + 10*0x400 + 0x400);
   // printf("\n==========================================\n");
  
  romFile.close();

  initEmulator();

  /* ===== [存档改动①] 登记当前 ROM 身份（每次进游戏只做这一次） =====
   * 作用一：告诉 save.cpp「现在跑的是哪个 ROM」，据此拼出该游戏唯一的存档槽
   *         路径 = ROM 全路径 + ".nes1"，天然满足「每个游戏一个存档位」，
   *         且 .nes1 不会被上面的 scanDirectory() 当成游戏列进菜单。
   * 作用二：顺手把 header[16]+PRG+CHR 扫一遍算出 rom_hash 并缓存，
   *         之后每次存/读都只做一次 4 字节比较，不再重复扫 512KB。
   * 位置要求：必须在 romFile.close() 之后（此时 ROM 已完整搬进 cart.prg_rom/chr_rom，
   *           指纹才扫得到），且在切到 STATE_GAME_RUNNING 之前
   *           （否则第一次按 SAVE 时路径还是空的，只能报「no rom registered」）。
   * 与存档无关的既有逻辑一行未动。 */
  state_set_rom_path(filePath.c_str());

  // 👇 核心补丁：防止按键穿透到游戏内部
  // 强制等待菜单操作的按键全部松开，再进入游戏
  while (digitalRead(KEY_START) == LOW || digitalRead(KEY_SELECT) == LOW || digitalRead(KEY_A) == LOW || digitalRead(KEY_B) == LOW) {
    delay(10);  // 稍微等一下防抖
  }
  currentState = STATE_GAME_RUNNING;
  Serial.println("[Success] Entering emulator");
}

void initEmulator() {
  gfx->fillScreen(RGB565_BLACK);
  joypadd.mask = 0;
  joypadd.offset = 0;
  joypadd.joypad = 0;
  apu_init();
  apu_audio_init();  // ROM 已从 SD 读完才开 I2S：BCLK(48k×32=1.536MHz) 不参与 SD 大块读取窗口
  //sprite_num = 0;
  memory_init(cart.prg_rom, cart.prg_rom_size);

  // 将 CHR ROM 装入 PPU 内存
  //ppu_copy(0x0000, cart.chr_rom, 0x2000);
  ppu_init();
  ppu_set_mirroring((cart.header[6] & 1));
  cpu_init();
  cpu.dma = false;
  count = 0;
  m_time = 0;
}

void button() {
  if (!digitalRead(KEY_A)) {
    joypadd.A = 1;
  } else {
    joypadd.A = 0;
  }

  if (!digitalRead(KEY_B)) {
    joypadd.B = 1;
  } else {
    joypadd.B = 0;
  }

  if (!digitalRead(KEY_START)) {
    joypadd.START = 1;
  } else {
    joypadd.START = 0;
  }

  if (!digitalRead(KEY_SELECT)) {
    joypadd.SELECT = 1;
  } else {
    joypadd.SELECT = 0;
  }

  if (!digitalRead(KEY_UP)) {
    joypadd.U = 1;
  } else {
    joypadd.U = 0;
  }

  if (!digitalRead(KEY_DOWN)) {
    joypadd.D = 1;
  } else {
    joypadd.D = 0;
  }

  if (!digitalRead(KEY_LEFT)) {
    joypadd.L = 1;
  } else {
    joypadd.L = 0;
  }

  if (!digitalRead(KEY_RIGHT)) {
    joypadd.R = 1;
  } else {
    joypadd.R = 0;
  }
}
// ?? 核心：这里必须是你原来 emu_run() 里面那个 for (scanline = 0; scanline < 262; scanline++) 的逻辑
// 千万别在里面写 while(true) 死循环，否则状态机就卡死了！
void emu_run_frame() {
  int rem = 0;  // 跨帧不重置
  //int ticks = 0;

  uint32_t ppu_time = 0;
  uint32_t p = 0;
  uint32_t cpu_time = 0;
  uint32_t c = 0;
  uint32_t d = 0;
  while (true)  //暂时不退出，游戏一直进行
  {
    //═══ 帧准备 ═══
    //palette_generate(nes);
    //apu_frame(nes);
    ppu.status.STATUS_S = 0;
    ppu.status.STATUS_O = 0;
    count = 0;
    //ppu.STATUS_S = 0;
    //ppu.STATUS_O = 0;
    uint32_t start = micros();
    c = 0;
    m_time = 0;
    //ppu.scanline++;
    button();
    apu_run();
    // ═══ 262 行统一循环（含可见 + vblank + pre - render）═══
    for (int scanline = 0; scanline < 262; scanline++) {
      //1. 计算本行 CPU ticks（分数累加）
      int ticks = 113;
      rem += 2;
      if (rem >= 3) {
        rem -= 3;
        ticks = 114;
      }
      //else
      //{
      //    ticks = 113;
      //}
      // ppu.scanline++;
      //2. 可见行(0~239) 才渲染
      if (scanline < 240) {

        ppu_build_palette_cache();  //给每一行建立调色板缓存数据，避免重复计算
        //if (ppu.mask.MASK_s) {
        //prepare_sprite_scanline(i);
        //}
        //ppu_time = micros();
        if (ppu.mask.MASK_b) {
          ppu_draw_background_scanlinee(scanline);
        } else {
          fill_line(scanline);
        }

        if (ppu.mask.MASK_s && ppu.sprite_num != 0 && scanline == ppu.sprite_scanline && scanline != 0) {
          ppu_draw_sprite_scanline(scanline);
        }
        ppu.sprite_num = 0;
        if (ppu.mask.MASK_s) {
          prepare_sprite_scanline(scanline);
        }
        //# 3. CPU 执行 — 前半段(dot 0~254)
        //cpu_execute(nes, nes.timing.line_split);  //# 85,前半段固定为85
        //printf("1111       %d\n",ppu.fine_x);

        //if (cart.mapper->vtable->irq_trigger) {
        //  cart.mapper->vtable->irq_trigger(cart.mapper);
        //}

        //int n = 85 - (ppu.ppu_count * (85/256));
        // int sub = (ppu.ppu_count * 85) / 256;
        //int n = 85 - sub;
        //  printf("%d  %d\n",ppu.ppu_count,  n);
        //int n = 85 - 85;

        int n = (ppu.ppu_count + 1) * 85 / 256;
        // printf("%d  %d\n",ppu.ppu_count,  n);
        cpu_time = micros();
        //n=0;
        cpu_run(n);
        if (ppu.ppu_sprite_hit_occured) {
          ppu.ppu_sprite_hit_occured = false;
          ppu.status.STATUS_S = 1;
        }
        //if(ppu_sprite_hit_occured){
          
        cpu_run(85-n);
        cpu_time = micros() - cpu_time;
        c += cpu_time;

        //cpu_run(85);


        //4. PPU 行末地址回绕(dot 256 / 257)
        if (ppu.mask.MASK_b || ppu.mask.MASK_s) {
          ppu.oamaddr = 0;
          // https://www.nesdev.org/wiki/PPU_scrolling#At_dot_256_of_each_scanline

          if ((ppu.v.fine_y) < 7) {
            ppu.v.fine_y++;
          } else {
            ppu.v.fine_y = 0;
            uint8_t y = (uint8_t)(ppu.v.coarse_y);
            if (y == 29) {
              y = 0;
              ppu.v.reg ^= 0x0800;
            } else if (y == 31) {
              y = 0;
            } else {
              y++;
            }
            ppu.v.coarse_y = y;
          }
          // https://www.nesdev.org/wiki/PPU_scrolling#At_dot_257_of_each_scanline
          // v: ....A.. ...BCDEF <- t: ....A.. ...BCDEF
          ppu.v.reg = (ppu.v.reg & (uint16_t)0xFBE0) | (ppu.t.reg & (uint16_t)0x041F);
          //nes->nes_ppu.v_reg = (nes->nes_ppu.v_reg & (uint16_t)0xFBE0) | (nes->nes_ppu.t_reg & (uint16_t)0x041F);
        }

        //if (cart.mapper->vtable->irq_trigger) {
        //  cart.mapper->vtable->irq_trigger(cart.mapper);
        //}

        if (cart.mapper->irq_trigger) {
          cart.mapper->irq_trigger(cart.mapper);
        }
        //if (nes->nes_mapper.mapper_hsync) {
        //nes->nes_mapper.mapper_hsync(nes);
        //}
        //cpu_run(85);
        //# 5. CPU 执行 — 后半段(dot 255~340)
        //cpu_execute(nes, ticks - nes.timing.line_split);  //# 28 or 29
        //printf("3333       %d\n",ppu.fine_x);
        cpu_time = micros();
        cpu_run(ticks - 85);
        if ((uint16_t)scanline % APU_FRAME_DIVISOR == (uint16_t)(APU_FRAME_DIVISOR - 1u)) {
                
                apu_run();
               
            }
        cpu_time = micros() - cpu_time;
        c += cpu_time;
        //printf("4444       %d\n",ppu.fine_x);
        //sprite_num = 0;
      } else {
        if (scanline == 240) {
          ppu.status.STATUS_V = 1;  //# VBlank 开始  Set VBlank flag (241 line)
          if (ppu.ctrl.CTRL_V) {
            cpu.irq_nmi = 1;
          }
          //ppu_set_sprite_0_hit(false);
          //cpu.irq_nmi = 1;
          //if (nes->nes_mapper.mapper_vsync)
          //nes->nes_mapper.mapper_vsync(nes);
        }

        if (scanline == 261) {
          ppu.status.ppu_status = 0;  // Clear:VBlank,Sprite 0,Overflow
          cpu.dma = false;
        }

        if (cpu.dma == true && scanline > 255) {
          continue;
        }

        //cpu_execute(nes, ticks);
        cpu_time = micros();
        cpu_run(ticks);
        cpu_time = micros() - cpu_time;
        c += cpu_time;
        if ((ppu.mask.MASK_b || ppu.mask.MASK_s) && scanline == 261) {
          // Dot 257 copies horizontal scroll bits, then dots 280-304 copy vertical bits.
          // At line granularity this is equivalent to syncing the full VRAM address.
          // https://www.nesdev.org/wiki/PPU_scrolling#During_dots_280_to_304_of_the_pre-render_scanline_(end_of_vblank)
          ppu.v.reg = ppu.t.reg;
        }
      }
      // APU 每 N 行触发一次
      //if (i % nes->timing.apu_frame_divisor == nes->timing.apu_frame_divisor - 1) {
      //nes_apu_frame(nes);
      //}
    }
    //# ═══ 帧提交 ═══
    //draw_frame(nes);
    /*
    screen_scale_nearest_block(screen, screen_big, 0);
gfx->draw16bitRGBBitmap(32, 0, screen_big, 512, 120);

screen_scale_nearest_block(screen, screen_big, 120);
gfx->draw16bitRGBBitmap(32, 120, screen_big, 512, 120);

screen_scale_nearest_block(screen, screen_big, 240);
gfx->draw16bitRGBBitmap(32, 240, screen_big, 512, 120);

screen_scale_nearest_block(screen, screen_big, 360);
gfx->draw16bitRGBBitmap(32, 360, screen_big, 512, 120);
*/
    gfx->draw16bitRGBBitmap(32, 0, screen, 256, 240);
    start = micros() - start;

    // —— 帧率探针：每 240 帧(约4秒)汇总打印一次平均 FPS，精确到 3 位小数 ——
    // 旧写法 int fps = 1000000/start 是整数除法，60.0988 会被截成 60；
    // 且逐帧 printf 一行(~10字符≈0.9ms UART)本身就在拖慢被测对象(观测者效应)，
    // 单帧时间还受 I2S 描述符 5ms 粒度量化，瞬时值在 45~80 乱跳没有意义。
    // 手法与 apu 千分位 798/799 同款：先把小数"升格"成千分位整数再拆位打印。
    static uint32_t fps_acc_us = 0, fps_n = 0, fps_min = ~0u, fps_max = 0;
    fps_acc_us += start;
    fps_n++;
    if (start < fps_min) fps_min = start;
    if (start > fps_max) fps_max = start;
    if (fps_n >= 240) {
        // fps×1000 = 帧数×10^9 / 总µs（10^9 用 uint64 中间量，结果仍是整数）
        uint32_t f1000 = (uint32_t)(((uint64_t)fps_n * 1000000000ULL) / fps_acc_us);
        printf("FPS = %u.%03u   frame_us min=%u avg=%u max=%u mapper_id=%d\n",
               (unsigned)(f1000 / 1000), (unsigned)(f1000 % 1000),
               (unsigned)fps_min, (unsigned)(fps_acc_us / fps_n), (unsigned)fps_max, mapper_num);
        fps_acc_us = 0; fps_n = 0; fps_min = ~0u; fps_max = 0;
    }
    int fps = (int)(1000000ULL / (start ? start : 1));  // 仅保留给下面的屏幕叠加(已注释)用
    //printf("ppu time = %u  %u\n",p,d);
    //printf("cpu time = %u\n", c);
    //printf("all time = %u  %u  %u %d\n", start, count, m_time, fps);

    /* ===== [存档改动②] 游戏内 SAVE / RESTORE 独立按键 + 屏上提示(OSD) =====
     * KEY_SAVE(GPIO12)    = 存档：把此刻整机状态写成快照，已有档自动覆盖
     * KEY_RESTORE(GPIO11) = 读档：有档且十道校验全通过才恢复；没档则静默继续游戏
     *
     * 为什么用独立按键而不是组合键（这不只是"按键富裕"，而是正确性问题）：
     *   上一版借用 SELECT+UP 时，button() 在同一帧已经把 SELECT 和 UP 写进了
     *   joypadd 的位域，于是 NES 真的会收到"Select+Up 同时按下"——
     *   对读 $4016 序列敏感的游戏（走菜单、双人切换、调试组合）就是外部输入污染。
     *   KEY_SAVE / KEY_RESTORE 都不在 button() 读的那 8 根脚里，也不在 joypadd 的
     *   位域里，$4016 串行流一位都不会被改动 —— 存档通道与游戏输入通道彻底解耦。
     *
     * ⚠ 前提：这两根脚必须在 setup() 里 pinMode(..., INPUT_PULLUP)（已补，见改动③）。
     *   忘了配的话 GPIO 悬空，电平随机抖动 = 游戏里每隔几秒自己存一次档，
     *   比任何逻辑 bug 都难查（现象是"我没按键它怎么存了"）。
     *
     * 为什么恰好插在这里：本行处于「帧已 blit 到屏（上方的 draw16bitRGBBitmap）
     *   之后、下一帧帧首的 button()/apu_run() 之前」。此刻 CPU 停在指令边界、
     *   PPU 停在行边界、APU 停在 4 段节拍的间隙之外 —— 三颗时钟的心脏同时静止，
     *   抓下来的整机状态才是自洽的一份，读回去才可能一模一样地继续跑。
     *   若在 cpu_run() 中途抓，pc 停在指令中间、ppu 的 x 停在点中间，存进去就是残骸。
     *
     * 为什么 while 空转等松手：主循环约 60Hz，不锁一下，一次长按会连存上百次档，
     *   每次还带一趟 I2S 重启 + 28KB 写盘（写法照抄下面的 SELECT+START 退出键）。
     * 为什么按"帧边界 + 松手才动作"而不做状态机防抖：这两件事都是低频、
     *   重操作（几十毫秒级），锁一帧完全不影响体验，代码却短一半。 */
    static uint32_t s_osd_until = 0;         // OSD 消失时刻(ms)
    static const char *s_osd_text = NULL;    // 当前提示文案，NULL = 不显示

    if (!digitalRead(KEY_SAVE)) {
      while (!digitalRead(KEY_SAVE)) { delay(10); }   // 等松手，防连发
      s_osd_text = save_game() ? "SAVED" : "SAVE FAIL";
      s_osd_until = millis() + 1500;
    } else if (!digitalRead(KEY_RESTORE)) {
      while (!digitalRead(KEY_RESTORE)) { delay(10); }   // 等松手，防连发
      {
        /* 返回语义写在 save.h：1=已恢复 0=没有存档(无事发生) -1=有档但被拒绝 */
        int rr = restore_game();
        s_osd_text = (rr == 1) ? "RESTORED" : (rr == 0 ? "NO SAVE" : "SAVE BAD");
      }
      s_osd_until = millis() + 1500;
    }

    /* OSD 悬浮条：必须画在 blit 之后，否则会被下一帧画面整块盖掉；
     * 靠「每次触发续命 1.5s + 每帧重画一遍」实现，帧边界天然不闪烁。
     * 有意不调用 setTextSize/setTextColor：本工程全程只用 setCursor+print，
     *   默认前景=背景=0xFFFF（即无底色），压在下面这条 fillRect 黑底上正好是白字黑底；
     *   不去改文字状态，退出回菜单后 drawUI() 的观感就不会被存档功能污染。
     * 用 millis() 而不是帧计数做超时：跨游戏会话自动失效，不会把提示残留到下一局。
     * (int32_t) 强转做无回绕误差的到期比较，和 798/799 那套「升格成千分位整数」是同一思路。 */
    if (s_osd_text && (int32_t)(s_osd_until - millis()) > 0) {
      gfx->fillRect(36, 214, 150, 22, RGB565_BLACK);
      gfx->setCursor(40, 218);
      gfx->print(s_osd_text);
    }

    if (!digitalRead(KEY_SELECT) && !digitalRead(KEY_START)) {
      // 等待按键松开，防误触
      while (!digitalRead(KEY_SELECT) || !digitalRead(KEY_START)) { delay(10); }
      exitGame();
      break;
    }

    // gfx->setCursor(0, 0);
    //  gfx->println("FPS");
    //  gfx->setCursor(0, 20);
    //  gfx->fillRect(0, 0, 30, 90, RGB565_BLACK);
    //  gfx->println(fps);

    //printf("666\n");
    //nes_frame(nes);  //# 输入 / 退出检查
  }
  // gfx->fillScreen(RGB565_BLACK);
}

void exitGame() {
  apu_audio_deinit();  // 回菜单前先关 I2S：停 BCLK/LRC 翻转，菜单 SD 读取窗口无干扰源
  free(cart.mapper);
  cart.mapper = NULL;
  Serial.println("[System] Exiting...");
  freeGameMemory();
  currentState = STATE_FILE_LIST;
  gfx->fillScreen(RGB565_BLUE);
  pageChanged = true;
  drawUI();
}

// =============================================================================
// 按键与菜单逻辑
// =============================================================================
Button getButton() {
  if (!digitalRead(KEY_UP)) return UP;
  if (!digitalRead(KEY_DOWN)) return DOWN;
  if (!digitalRead(KEY_LEFT)) return LEFT;
  if (!digitalRead(KEY_RIGHT)) return RIGHT;
  if (!digitalRead(KEY_START)) return START;
  if (!digitalRead(KEY_SELECT)) return EXIT;
  return NONE;
}

void handleMenuInput(Button btn) {
  int totalPages = (totalGames + GAMES_PER_PAGE - 1) / GAMES_PER_PAGE;
  if (totalPages == 0) return;
  pageChanged = false;

  switch (btn) {
    case UP:
      if (selectedIndex > 0) selectedIndex--;
      else {
        selectedIndex = totalGames - 1;
        pageChanged = true;
      }
      break;
    case DOWN:
      if (selectedIndex < totalGames - 1) selectedIndex++;
      else {
        selectedIndex = 0;
        pageChanged = true;
      }
      break;
    case LEFT:
      currentPage--;
      if (currentPage < 0) currentPage = totalPages - 1;
      selectedIndex = currentPage * GAMES_PER_PAGE;
      if (selectedIndex >= totalGames) selectedIndex = totalGames - 1;
      pageChanged = true;
      break;
    case RIGHT:
      currentPage++;
      if (currentPage >= totalPages) currentPage = 0;
      selectedIndex = currentPage * GAMES_PER_PAGE;
      if (selectedIndex >= totalGames) selectedIndex = totalGames - 1;
      pageChanged = true;
      break;
    case START:
      if (totalGames > 0) loadNESGame(gameList[selectedIndex].fullPath);
      return;
    default:
      break;
  }

  int newPage = selectedIndex / GAMES_PER_PAGE;
  if (newPage != currentPage) {
    currentPage = newPage;
    pageChanged = true;
  }
}

void drawUI() {
  int startIdx = currentPage * GAMES_PER_PAGE;
  int endIdx = startIdx + GAMES_PER_PAGE;
  if (endIdx > totalGames) endIdx = totalGames;
  int ascent = 16;

  if (pageChanged) {
    gfx->fillRect(LIST_START_X, LIST_START_Y - ascent, gfx->width() - LIST_START_X, LINE_H * GAMES_PER_PAGE, RGB565_BLUE);
    for (int i = startIdx; i < endIdx; i++) {
      int row = i - startIdx;
      int y = LIST_START_Y + row * LINE_H;
      gfx->setCursor(LIST_START_X, y);
      if (i == selectedIndex) gfx->print("-> ");
      else gfx->print("   ");
      gfx->print(i + 1);
      gfx->print(". ");
      gfx->print(gameList[i].displayName);
    }
    oldArrowX = LIST_START_X;
    oldArrowY = LIST_START_Y + (selectedIndex - startIdx) * LINE_H;
  } else {
    gfx->fillRect(oldArrowX, oldArrowY - ascent, gfx->width() - LIST_START_X, LINE_H, RGB565_BLUE);
    int oldRowIdx = startIdx + (oldArrowY - LIST_START_Y) / LINE_H;
    gfx->setCursor(LIST_START_X, oldArrowY);
    gfx->print("   ");
    gfx->print(oldRowIdx + 1);
    gfx->print(". ");
    gfx->print(gameList[oldRowIdx].displayName);

    int newY = LIST_START_Y + (selectedIndex - startIdx) * LINE_H;
    gfx->setCursor(LIST_START_X, newY);
    gfx->print("-> ");
    gfx->print(selectedIndex + 1);
    gfx->print(". ");
    gfx->print(gameList[selectedIndex].displayName);
    oldArrowY = newY;
  }

  int totalPages = (totalGames + GAMES_PER_PAGE - 1) / GAMES_PER_PAGE;
  gfx->fillRect(LIST_START_X, gfx->height() - 16 - ascent, 80, LINE_H, RGB565_BLUE);
  gfx->setCursor(LIST_START_X, gfx->height() - 16);
  gfx->print("Page: ");
  gfx->print(currentPage + 1);
  gfx->print("/");
  gfx->print(totalPages);
}

// =============================================================================
// Setup
// =============================================================================
void setup() {
  Serial.begin(115200);
  // apu_audio_init();  ← 已移到 initEmulator()：菜单扫描 + 256KB ROM 加载全程 I2S 静默，
  //                       规避 BCLK 连续方波与 SDMMC 大传输并发时的 0x109 总线错误
  pinMode(KEY_A, INPUT_PULLUP);
  pinMode(KEY_B, INPUT_PULLUP);
  pinMode(KEY_START, INPUT_PULLUP);
  pinMode(KEY_SELECT, INPUT_PULLUP);
  pinMode(KEY_UP, INPUT_PULLUP);
  pinMode(KEY_DOWN, INPUT_PULLUP);
  pinMode(KEY_LEFT, INPUT_PULLUP);
  pinMode(KEY_RIGHT, INPUT_PULLUP);

  /* ===== [存档改动③] SAVE / RESTORE 两个功能键的引脚配置 =====
   * INPUT_PULLUP 是硬性前提，不是可选的风格：这两根脚若留在默认输入态就是悬空，
   * 感应到的电荷会让 digitalRead() 随机翻低，表现为"没按键却自己存档/自己读档"，
   * 而每次存档还顺带重启一次 I2S（屏幕卡一帧 + 声音断一下），现场看着像随机死机。
   * 接线约定与其他 8 个键一致：按键一端接 GPIO，另一端接 GND，按下=LOW。
   * 它们只被这里的 pinMode 和 emu_run_frame() 里的存档热键读取，
   * 不进 button()、不进 joypadd，因此对 NES 侧 $4016 完全透明。 */
  pinMode(KEY_SAVE, INPUT_PULLUP);
  pinMode(KEY_RESTORE, INPUT_PULLUP);

  gfx->setUTF8Print(true);
  gfx->setFont(u8g2_font_unifont_t_chinese);
  gfx->begin();
  gfx->fillScreen(RGB565_BLUE);

  /* 1-bit + 20MHz：原 4-bit 配置在 SD 写入时持续 0x109(INVALID_CRC)，
   * 已由 SD_I2S_WriteTest 验证：4-bit(4/10/20/40MHz) 全失败，
   * 1-bit(4/20MHz) 在 I2S 开启/关闭时写 28KB 均正常。 */
  if (!SD_MMC.begin("/sdcard", true, false, 20000)) {
    while (1)
      ;
  }
  File root = SD_MMC.open("/");
  scanDirectory(root);
  root.close();

  if (totalGames > 0) {
    selectedIndex = 0;
    currentPage = 0;
  }
  pageChanged = true;
  drawUI();
}

// =============================================================================
// 非阻塞主循环
// =============================================================================
void loop() {
  unsigned long now = millis();

  if (currentState == STATE_FILE_LIST) {
    Button btn = getButton();
    if (btn != NONE) {
      if (lastBtn == NONE) {
        if (now - keyPressStart > KEY_DEBOUNCE) {
          gfx->fillRect(100, 196, 220, 42, RGB565_BLUE);
          handleMenuInput(btn);
          if (currentState == STATE_FILE_LIST) drawUI();
          keyPressStart = now;
          lastRepeatTime = now;
        }
      } else {
        if (now - keyPressStart >= KEY_FIRST_DELAY) {
          if (now - lastRepeatTime >= KEY_REPEAT_INTERVAL) {
            handleMenuInput(btn);
            if (currentState == STATE_FILE_LIST) drawUI();
            lastRepeatTime = now;
          }
        }
      }
    }
    if (btn == NONE) {
      keyPressStart = 0;
      lastRepeatTime = 0;
    }
    lastBtn = btn;

    delay(20);  // UI 状态允许 delay
  } else if (currentState == STATE_GAME_RUNNING) {
    // 1. 跑一帧，绝不能有 delay 和 while(true)
    emu_run_frame();

    // 2. 映射游戏按键
    // joypadd.A = !digitalRead(KEY_A);
    // joypadd.B = !digitalRead(KEY_B);
    // joypadd.START = !digitalRead(KEY_START);
    // joypadd.SELECT = !digitalRead(KEY_SELECT);
    // joypadd.U = !digitalRead(KEY_UP);
    // joypadd.D = !digitalRead(KEY_DOWN);
    // joypadd.L = !digitalRead(KEY_LEFT);
    // joypadd.R = !digitalRead(KEY_RIGHT);

    // 3. 检查退出组合键 (SELECT + START)
    /*
        if (!digitalRead(KEY_SELECT) && !digitalRead(KEY_START)) {
            // 等待按键松开，防误触
            while(!digitalRead(KEY_SELECT) || !digitalRead(KEY_START)) { delay(10); }
            exitGame();
        }
        */
  }
}