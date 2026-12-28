#include "mapper_004.h"
#include <stdlib.h>

//R0 R1 R2 R3 R4 R5
//R6 R7
static uint8_t* prg_ptr[2];
static uint8_t* prg_second_last_ptr;
static uint8_t* prg_last_ptr;

static uint8_t* chr_ptr[8];

static uint8_t* prg_table[2][4];
// ========== 函数实现 ==========

static uint8_t cpu_read(void* self, uint16_t addr) {
  Mapper004* m = (Mapper004*)self;
  uint8_t idx = (addr >> 13) & 3;  // 区间号 0-3
  return prg_table[m->P][idx][addr & 0x1FFF];
}

static bool cpu_write(void* self, uint16_t addr, uint32_t* mapped_addr, uint8_t data) {
  Mapper004* m = (Mapper004*)self;

  if (addr >= 0x8000) {
    if (m->base.chr_banks == 0) {
      *mapped_addr = addr & (m->base.prg_banks > 1 ? 0x7FFF : 0x3FFF);
      return true;
    }
  }
  return false;
}

static uint8_t ppu_read(void* self, uint16_t addr) {
  Mapper004* m = (Mapper004*)self;
  // 槽号 = 2KB区间号(addr>>11) * 2 + 半区((addr>>10)&1)
  uint8_t slot = (addr >> 11) * 2 + ((addr >> 10) & 1);
  // C=1 时两组互换（R0/R1 ↔ R2-R5），用异或实现无分支
  slot ^= (m->C << 2);
  return chr_ptr[slot][addr & 0x3FF];
}

static bool ppu_write(void* self, uint16_t addr, uint32_t* mapped_addr) {
  Mapper004* m = (Mapper004*)self;

  if (addr <= 0x1FFF && m->base.chr_banks == 0) {
    *mapped_addr = addr;
    return true;
  }
  return false;
}

static void reset(void* self) {
}

static MirrorMode mirror(void* self) {
  return MIRROR_HARDWARE;
}

static bool irq_state(void* self) {
  return false;
}

static void irq_clear(void* self) {
}

static void scanline(void* self) {
}

static void mapper_bank_select(Mapper004* m, uint8_t data) {
  m->bank_select = data;
  //0: two 2 KiB banks at $0000-$0FFF, four 1 KiB banks at $1000-$1FFF;
  //1: two 2 KiB banks at $1000-$1FFF, four 1 KiB banks at $0000-$0FFF)
}

static inline uint16_t prg_8k_bank() {
  return cart.prg_rom_size ? cart.prg_rom_size / PRG_8K : 1;
}

static inline uint16_t chr_1k_bank() {
  return cart.chr_rom_size ? cart.chr_rom_size / CHR_1K : 1;
}

static void bank_data(Mapper004* m, uint8_t data) {
  // 各粒度的 bank 数，直接从字节大小推，不依赖 header 单位约定
  uint16_t prg_8k = prg_8k_bank();  // 8K PRG bank 数
  uint16_t chr_1k = chr_1k_bank();
  uint8_t num = 0;
  switch (m->RRR) {
    case 0:
      chr_ptr[0] = cart.chr_rom + ((data & 0xFE) % chr_1k) * CHR_1K;
      chr_ptr[1] = cart.chr_rom + ((data | 0x01) % chr_1k) * CHR_1K;
      m->chr_bank[0] = (data & 0xFE) % chr_1k;
      m->chr_bank[1] = (data | 0x01) % chr_1k;
      break;
    case 1:
      chr_ptr[2] = cart.chr_rom + ((data & 0xFE) % chr_1k) * CHR_1K;
      chr_ptr[3] = cart.chr_rom + ((data | 0x01) % chr_1k) * CHR_1K;
      m->chr_bank[2] = (data & 0xFE) % chr_1k;
      m->chr_bank[3] = (data | 0x01) % chr_1k;
      break;
    case 2:
      num = data % chr_1k;
      chr_ptr[4] = cart.chr_rom + num * CHR_1K;
      m->chr_bank[4] = num;
      break;
    case 3:
      num = data % chr_1k;
      chr_ptr[5] = cart.chr_rom + num * CHR_1K;
      m->chr_bank[5] = num;
      break;
    case 4:
      num = data % chr_1k;
      chr_ptr[6] = cart.chr_rom + num * CHR_1K;
      m->chr_bank[6] = num;
      break;
    case 5:
      num = data % chr_1k;
      chr_ptr[7] = cart.chr_rom + num * CHR_1K;
      m->chr_bank[7] = num;
      break;
    case 6:
      prg_ptr[0] = cart.prg_rom + (data % prg_8k) * PRG_8K;
      prg_table[0][0] = prg_ptr[0];  // P=0, 区间0 = R6
      prg_table[1][2] = prg_ptr[0];  // P=1, 区间2 = R6
      m->prg_bank[0] = data % prg_8k;
      break;
    case 7:
      prg_ptr[1] = cart.prg_rom + (data % prg_8k) * PRG_8K;
      prg_table[0][1] = prg_ptr[1];  // 区间1 = R7（P 无关）
      prg_table[1][1] = prg_ptr[1];
      m->prg_bank[1] = data % prg_8k;
      break;
    default:
      break;
  }
}

static void nametable_change(uint8_t data) {
  ppu_set_mirroring((data & 0x01) ^ 1);
}

static void prg_ram_protect(Mapper004* m, uint8_t data) {
  m->base.prg_ram_protect = data;
}

static void IRQ_latch(Mapper004* m, uint8_t data) {
  m->irq_latch = data;
}

static void IRQ_reload(Mapper004* m, uint8_t data) {
  m->irq_reload = 1;
}

static void IRQ_disable(Mapper004* m, uint8_t data) {
  m->irq_enable = 0;
}

static void IRQ_enable(Mapper004* m, uint8_t data) {
  m->irq_enable = 1;
}

static void register_write(void* self, uint16_t addr, uint8_t data) {
  Mapper004* m = (Mapper004*)self;
  uint8_t odd = addr & 0x01;

  if (0x8000 <= addr && addr <= 0x9FFF) {
    if (!odd) {
      mapper_bank_select(m, data);
    } else {
      bank_data(m, data);
    }
  } else if (0xA000 <= addr && addr <= 0xBFFF) {
    if (!odd) {
      nametable_change(data);
    } else {
      prg_ram_protect(m, data);
    }
  } else if (0xC000 <= addr && addr <= 0xDFFF) {
    if (!odd) {
      IRQ_latch(m, data);
    } else {
      IRQ_reload(m, data);
    }
  } else if (0xE000 <= addr && addr <= 0xFFFF) {
    if (!odd) {
      IRQ_disable(m, data);
      //IRQ_enable(m, data);
      cpu.irq_pending = 0;
    } else {
      IRQ_enable(m, data);
      //IRQ_disable(m, data);
      //cpu.irq_pending = 0;
    }
  }
}

/*
  https://www.nesdev.org/wiki/MMC3
  这是 MMC3 最核心的时序规则：
  Counter operation:
    1. When the IRQ is clocked (filtered A12 0→1), the counter value is checked - if zero or the reload flag is true, 
       it's reloaded with the IRQ latched value at $C000; otherwise, it decrements.
    2. If the IRQ counter is zero and IRQs are enabled ($E001), an IRQ is triggered. 
       The "alternate revision" checks the IRQ counter transition 1→0, whether from decrementing or reloading.
    当 IRQ 被时钟触发（滤波后的 A12 0→1）时，会检查计数器的值——如果为零或重载标志为真，就用 $C000 处的 IRQ 锁存值重新加载；否则就递减。 
    如果 IRQ 计数器为零且 IRQ 已启用（$E001），则会触发 IRQ。"alternate revision" 会检查 IRQ 计数器从 1→0 的跳变，无论这个跳变来自递减还是重载。
    本实现采用普通 MMC3B/C（normal）语义：每次 clock 后检查 counter == 0 && enable，不采用 alternate 的 1→0 跳变判定。
*/
static void irq_trigger(void* self) {
  Mapper004* m = (Mapper004*)self;
  //渲染关闭跳过
  if (!ppu.mask.MASK_s && !ppu.mask.MASK_b) return;

  if (m->irq_counter == 0 || m->irq_reload) {
    m->irq_counter = m->irq_latch;
    m->irq_reload = 0;
  } else {
    m->irq_counter--;
  }

  if (m->irq_counter == 0 && m->irq_enable) {
    cpu.irq_pending = 1;
  }
}
/*
mapper4保存内容较多，格式如下:
data[0-7]: 对应的chr r0-r7
data[8-9]: 对应prg r6 r7
data[10]: bank_select
data[11]: irq_counter;
data[12]: irq_latch;
data[13]: irq_reload;
data[14]: irq_enable;
data[15]: prg_ram_protect
共 16 字节，契约上限 NES_MAPPER_STATE_CAP(16)，台账与 static_assert 见 save.h；
*/
static void mapper_004_save(void* self, uint8_t* data) {
  Mapper004* m = (Mapper004*)self;
  for (uint8_t i = 0; i < 8; i++) {
    data[i] = m->chr_bank[i];
  }
  data[8] = m->prg_bank[0];
  data[9] = m->prg_bank[1];

  data[10] = m->bank_select;
  data[11] = m->irq_counter;
  data[12] = m->irq_latch;
  data[13] = m->irq_reload;
  data[14] = m->irq_enable;
  data[15] = m->base.prg_ram_protect;
}

//写入侧 save()已按实际 PRG/CHR 容量取模，因此此处按契约直接还原指针，CHR ROM 前提见构造函数头注释
static void mapper_004_restore(void* self, uint8_t* data) {
  Mapper004* m = (Mapper004*)self;

  for (uint8_t i = 0; i < 8; i++) {
    m->chr_bank[i] = data[i];
    chr_ptr[i] = cart.chr_rom + data[i] * CHR_1K;
  }

  m->prg_bank[0] = data[8];
  prg_table[0][0] = cart.prg_rom + data[8] * PRG_8K;
  prg_table[1][2] = cart.prg_rom + data[8] * PRG_8K;

  m->prg_bank[1] = data[9];
  prg_table[0][1] = cart.prg_rom + data[9] * PRG_8K;
  prg_table[1][1] = cart.prg_rom + data[9] * PRG_8K;

  m->bank_select = data[10];
  m->irq_counter = data[11];
  m->irq_latch = data[12];
  m->irq_reload = data[13];
  m->irq_enable = data[14];
  m->base.prg_ram_protect = data[15];
}

static void mapper_004_destroy(void* self) {
  Mapper004* m = (Mapper004*)self;
  free(m);
}

// ========== 构造函数 ==========
//默认MMC3(mapper4)类游戏，存在chr_rom情况，CHR-RAM 克隆板不在支持承诺范围
Mapper004* mapper_004_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks) {
  Mapper004* m = (Mapper004*)malloc(sizeof(Mapper004));
  if (!m) return NULL;

  //直接填充函数指针
  m->base.cpu_read = cpu_read;
  m->base.cpu_write = cpu_write;
  m->base.ppu_read = ppu_read;
  m->base.ppu_write = ppu_write;
  m->base.reset = reset;
  m->base.mirror = mirror;
  m->base.irq_state = irq_state;
  m->base.irq_clear = irq_clear;
  m->base.scanline = scanline;
  m->base.register_write = register_write;
  m->base.irq_trigger = irq_trigger;
  m->base.mapper_save = mapper_004_save;
  m->base.mapper_restore = mapper_004_restore;
  m->base.mapper_destroy = mapper_004_destroy;
  m->base.prg_banks = prg_banks;
  m->base.chr_banks = chr_banks;
  m->base.prg_ram_protect = 0;

  m->base.cart = cart;
  printf("mapper4 prg_rom_size = %u\n", cart->prg_rom_size);

  //初始化整个mapper4参数
  uint16_t banks = cart->prg_rom_size / PRG_8K;  //真正8k的数量
  prg_last_ptr = cart->prg_rom + (banks - 1) * PRG_8K;
  prg_second_last_ptr = cart->prg_rom + (banks - 2) * PRG_8K;

  for (int i = 0; i < 8; i++) {
    chr_ptr[i] = cart->chr_rom;  // R0-R7 = 0
    m->chr_bank[i] = 0;
  }
  m->bank_select = 0;
  m->irq_counter = 0;
  m->irq_latch = 0;
  m->irq_reload = 0;
  m->irq_enable = 0;

  prg_table[0][2] = prg_second_last_ptr;  // P=0, 区间2 = 倒数第二
  prg_table[1][0] = prg_second_last_ptr;  // P=1, 区间0 = 倒数第二
  prg_table[0][3] = prg_last_ptr;         // 区间3 = 最后（P 无关）
  prg_table[1][3] = prg_last_ptr;

  m->prg_bank[0] = 0;
  m->prg_bank[1] = 0;
  prg_table[0][0] = cart->prg_rom;
  prg_table[1][2] = cart->prg_rom;
  prg_table[0][1] = cart->prg_rom;
  prg_table[1][1] = cart->prg_rom;

  return m;
}