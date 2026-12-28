#include "mapper_000.h"
#include <stdlib.h>

static uint8_t* prg_ptr;
static uint8_t* chr_ptr;
static uint32_t prg_mod_size;
// ========== 函数实现 ==========

static uint8_t cpu_read(void* self, uint16_t addr) {
  return prg_ptr[(addr - PRG_32K) % prg_mod_size];
}

static bool cpu_write(void* self, uint16_t addr, uint32_t* mapped_addr, uint8_t data) {
  Mapper000* m = (Mapper000*)self;
  return true;
}

static uint8_t ppu_read(void* self, uint16_t addr) {
  return chr_ptr[addr];
}

static bool ppu_write(void* self, uint16_t addr, uint32_t* mapped_addr) {
  Mapper000* m = (Mapper000*)self;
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

static void register_write(void* self, uint16_t addr, uint8_t data) {
}

static void irq_trigger(void* self) {
}

static void mapper_000_save(void* self, uint8_t* data) {
}

/*
mapper0不需要做任何处理
*/
static void mapper_000_restore(void* self, uint8_t* data) {
}

static void mapper_000_destroy(void* self) {
  Mapper000* m = (Mapper000*)self;
  free(m);
}

// ========== 构造函数 ==========
Mapper000* mapper_000_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks) {
  Mapper000* m = (Mapper000*)malloc(sizeof(Mapper000));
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

  m->base.mapper_save = mapper_000_save;
  m->base.mapper_restore = mapper_000_restore;
  m->base.mapper_destroy = mapper_000_destroy;

  m->base.cart = cart;
  m->base.prg_banks = prg_banks;
  m->base.chr_banks = chr_banks;
  m->base.prg_ram_protect = 0;

  prg_mod_size = m->base.cart->prg_rom_size;
  printf("Mapper00 prg_rom_size = %u\n", m->base.cart->prg_rom_size);

  prg_ptr = cart->prg_rom;  //mapper0不存在切换直接赋值就可以了
  chr_ptr = chr_rom_flag ? cart->chr_rom : nullptr;
  return m;
}