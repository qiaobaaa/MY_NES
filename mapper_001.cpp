#include "mapper_001.h"
#include <stdlib.h>

static uint8_t* prg_ptr[2];
static uint8_t* chr_ptr[2];

static uint8_t cpu_read(void* self, uint16_t addr) {
  Mapper001* m = (Mapper001*)self;

  if (addr < 0xC000) {
    return prg_ptr[0][addr - 0x8000];
  }
  return prg_ptr[1][addr - 0xC000];
}

static bool cpu_write(void* self, uint16_t addr, uint32_t* mapped_addr, uint8_t data) {
  Mapper001* m = (Mapper001*)self;
  return true;
}

static uint8_t ppu_read(void* self, uint16_t addr) {
  if (addr < 0x1000) {
    return chr_ptr[0][addr];
  }
  return chr_ptr[1][addr - 0x1000];
}

static bool ppu_write(void* self, uint16_t addr, uint32_t* mapped_addr) {
  Mapper001* m = (Mapper001*)self;
  return true;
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

static inline uint16_t chr_4k_bank() {
  return cart.chr_rom_size ? cart.chr_rom_size / CHR_4K : 1;
}

static inline uint16_t chr_8k_bank() {
  return cart.chr_rom_size ? cart.chr_rom_size / CHR_8K : 1;
}

static inline uint8_t prg_16k_bank() {
  return cart.prg_rom_size ? cart.prg_rom_size / PRG_16K : 1;
}

static inline uint8_t prg_32k_bank() {
  uint8_t result = cart.prg_rom_size ? cart.prg_rom_size / PRG_32K : 1;
  return result ? result : 1;  // 16KB PRG 卡时商为 0，兜成 1
}

static void chr_bank0(Mapper001* m, uint8_t result) {
  if (!chr_rom_flag) return;
  uint8_t chr_num = result & 0x1F;
  if (m->C) {
    uint16_t chr_4k = chr_4k_bank();
    chr_num = chr_num % chr_4k;
    chr_ptr[0] = cart.chr_rom + chr_num * CHR_4K;
    m->chr_bank0 = chr_num;
  } else {
    uint16_t chr_8k = chr_8k_bank();
    chr_num = (chr_num >> 1) % chr_8k;
    chr_ptr[0] = cart.chr_rom + chr_num * CHR_8K;
    chr_ptr[1] = chr_ptr[0] + CHR_4K;

    m->chr_bank0 = chr_num * 2;
    m->chr_bank1 = m->chr_bank0 + 1;
  }
}

static void chr_bank1(Mapper001* m, uint8_t result) {
  if (!chr_rom_flag) return;
  if (m->C == 0) {
    return;
  }

  uint16_t chr_4k = chr_4k_bank();
  result = (result & 0x1F) % chr_4k;
  chr_ptr[1] = cart.chr_rom + result * CHR_4K;

  m->chr_bank1 = result;
}

static void prg_bank(Mapper001* m, uint8_t result) {

  uint8_t prg_num = result & 0x0F;

  //0, 1: switch 32 KiB at $8000, ignoring low bit of bank number
  //2: fix first bank at $8000 and switch 16 KiB bank at $C000
  //3: fix last bank at $C000 and switch 16 KiB bank at $8000
  if (m->P == 0 || m->P == 1) {
    uint8_t prg_32k = prg_32k_bank();
    prg_num = (prg_num >> 1) % prg_32k;
    prg_ptr[0] = cart.prg_rom + PRG_32K * prg_num;
    prg_ptr[1] = prg_ptr[0] + PRG_16K;

    m->prg_bank0 = prg_num * 2;
    m->prg_bank1 = m->prg_bank0 + 1;
  } else if (m->P == 2) {
    uint8_t prg_16k = prg_16k_bank();
    prg_num = prg_num % prg_16k;
    prg_ptr[0] = cart.prg_rom;
    prg_ptr[1] = cart.prg_rom + prg_num * PRG_16K;

    m->prg_bank0 = 0;
    m->prg_bank1 = prg_num;
  } else if (m->P == 3) {
    uint8_t prg_16k = prg_16k_bank();
    prg_num = prg_num % prg_16k;
    prg_ptr[0] = cart.prg_rom + prg_num * PRG_16K;
    prg_ptr[1] = cart.prg_rom + (m->base.prg_banks - 1) * PRG_16K;

    m->prg_bank0 = prg_num;
    m->prg_bank1 = m->base.prg_banks - 1;
  }
}

static void apply_control_restore(Mapper001* m) {
  if (m->M == 0) {
    ppu_set_mirroring(2);
  } else if (m->M == 1) {
    ppu_set_mirroring(3);
  } else if (m->M == 2) {
    ppu_set_mirroring(1);
  } else if (m->M == 3) {
    ppu_set_mirroring(0);
  }
}

static void control(Mapper001* m, uint8_t result) {
  m->control = result;

  apply_control_restore(m);
  prg_bank(m, m->prg_reg);
  chr_bank0(m, m->chr0_reg);
  chr_bank1(m, m->chr1_reg);
}

static void apply_control(Mapper001* m) {
  control(m, m->control);
}

/*
整体过程如下:
初始值  shift_register = 0x10(00010000)  要写入的值data = edcba
第一轮  
shift_register >>1 = 01000, tmp = (data & 1)<<4 = a0000, shift_register = shift_register | tmp = a1000, data = edcb
第二轮
shift_register >>1 = 0a100, tmp = (data & 1)<<4 = b0000, shift_register = shift_register | tmp = ba100, data = edc
第三轮
shift_register >>1 = 0ba10, tmp = (data & 1)<<4 = c0000, shift_register = shift_register | tmp = cba10, data = ed
第四轮
shift_register >>1 = 0cba1, tmp = (data & 1)<<4 = d0000, shift_register = shift_register | tmp = dcba1, data = e
第五轮
shift_register >>1 = dcba, tmp = (data & 1)<<4 = e0000, shift_register = shift_register | tmp = edcba, data = 0
send shift_register
shift_register = 0x10(00010000)

唯一的例外：data & 0x80（bit7=1 的复位写）永不丢弃，
write_burst > 1 且 bit7！= 1 两个条件同时成立才丢。
*/
static void register_write(void* self, uint16_t addr, uint8_t data) {
  Mapper001* m = (Mapper001*)self;

  if (!(data & 0x80) && cpu.write_burst > 1) return;  // 连续拍写，丢弃

  //这个区间会重置移位寄存器，也就是bit7是1会进行重置  0x80~0xFF
  if (data & 0x80) {
    m->shift_register = SHIFT_FLAG;  //使用哨兵, 符合原始结构
    m->control |= CONTROL_VALUE;     //硬件是 OR：保留 M（镜像）和 C（CHR 8K/4K），只把 P 强制成 3。
    apply_control(m);
    return;
  }

  uint8_t finished = m->shift_register & 0x01;  //第五次bit0才会是1
  //游戏逻辑天然会计数不需要去纠结到底是第几次
  m->shift_register = (uint8_t)((m->shift_register >> 1) | ((data & 1) << 4));

  if (!finished) return;

  uint8_t result = m->shift_register;

  //第五次写入完成后重置，第五次只会重置移位寄存器
  m->shift_register = SHIFT_FLAG;

  uint8_t select = (addr >> 13) & 0x03;
  switch (select) {
    case 0:  //Control (internal, $8000-$9FFF)
      control(m, result);
      break;
    case 1:  //CHR bank 0 (internal, $A000-$BFFF)
      m->chr0_reg = result;
      chr_bank0(m, result);
      break;
    case 2:  //CHR bank 1 (internal, $C000-$DFFF)
      m->chr1_reg = result;
      chr_bank1(m, result);
      break;
    case 3:  //PRG bank (internal, $E000-$FFFF)
      m->prg_reg = result;
      prg_bank(m, result);
      break;
    default:
      break;
  }
}

static void irq_trigger(void* self) {
}

/* 契约：本函数写 9 字节，容量台账与 static_assert 见 save.h NES_MAPPER_STATE_CAP */
static void mapper_001_save(void* self, uint8_t* data) {
  Mapper001* m = (Mapper001*)self;
  data[0] = m->control;
  data[1] = m->shift_register;
  data[2] = m->prg_bank0;
  data[3] = m->prg_bank1;
  data[4] = m->chr_bank0;
  data[5] = m->chr_bank1;

  data[6] = m->prg_reg;
  data[7] = m->chr0_reg;
  data[8] = m->chr1_reg;
}

/*
mapper1保存前九个字节，含义如下:
data[0]: 负责保存mapper1中的control
data[1]: 负责保存mapper1中的特有移位寄存器
data[2]: prg_ptr0相对于cart.prg_rom的偏移量，单位是PRG_16K
data[3]: prg_ptr1相对于cart.prg_rom的偏移量，单位是PRG_16K
data[4]: chr_ptr0相对于cart.chr_rom的偏移量，单位是CHR_4K
data[5]: chr_ptr1相对于cart.chr_rom的偏移量，单位是CHR_4K
data[6]: 负责保存mapper1中的prg_reg
data[7]: 负责保存mapper1中的chr0_reg
data[8]: 负责保存mapper1中的chr1_reg
写入侧 save()已按实际 PRG/CHR 容量取模，因此此处按契约直接还原指针
*/
static void mapper_001_restore(void* self, uint8_t* data) {
  Mapper001* m = (Mapper001*)self;
  m->control = data[0];
  apply_control_restore(m);
  m->shift_register = data[1];
  m->prg_bank0 = data[2];
  m->prg_bank1 = data[3];
  m->chr_bank0 = data[4];
  m->chr_bank1 = data[5];

  m->prg_reg = data[6];
  m->chr0_reg = data[7];
  m->chr1_reg = data[8];

  prg_ptr[0] = cart.prg_rom + (data[2]) * PRG_16K;
  prg_ptr[1] = cart.prg_rom + (data[3]) * PRG_16K;
  chr_ptr[0] = chr_rom_flag ? cart.chr_rom + data[4] * CHR_4K : nullptr;
  chr_ptr[1] = chr_rom_flag ? cart.chr_rom + data[5] * CHR_4K : nullptr;
}

static void mapper_001_destroy(void* self) {
  Mapper001* m = (Mapper001*)self;
  free(m);
}

// ========== 构造函数 ==========
Mapper001* mapper_001_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks) {
  Mapper001* m = (Mapper001*)malloc(sizeof(Mapper001));
  if (!m) return NULL;

  // 直接填充函数指针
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
  m->base.mapper_save = mapper_001_save;
  m->base.mapper_restore = mapper_001_restore;
  m->base.mapper_destroy = mapper_001_destroy;
  m->base.prg_banks = prg_banks;
  m->base.chr_banks = chr_banks;
  m->base.prg_ram_protect = 0;

  m->base.cart = cart;

  m->shift_register = SHIFT_FLAG;
  m->control = CONTROL_VALUE;

  m->prg_reg = 0;
  m->chr0_reg = 0;
  m->chr1_reg = 0;
  apply_control(m);

  printf("Mapper01 prg_rom_size = %u\n", m->base.cart->prg_rom_size);
  m->chr_bank0 = 0;
  m->chr_bank1 = 1;

  chr_ptr[0] = chr_rom_flag ? cart->chr_rom : nullptr;
  chr_ptr[1] = chr_rom_flag ? (cart->chr_rom + CHR_4K) : nullptr;
  return m;
}