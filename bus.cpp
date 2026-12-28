#include "bus.h"

uint8_t *prg_rom_ptr;
uint8_t *chr_rom_ptr;
int prg_rom_size;

uint8_t interal_ram[0x0800];  // 0000 ~ 07FF
uint8_t save_ram[0x2000];     // 6000 ~ 7FFF

uint8_t open_buss;

//2个16kb
uint8_t *pprg_rom[2];

void memory_init(uint8_t *prg_rom, int prg_rom_length) {
  prg_rom_ptr = prg_rom;
  prg_rom_size = prg_rom_length;
  if (prg_rom_size > 0x8000) {
    prg_rom_size = 0x8000;
  }
}

uint8_t apu_dmc_read(uint16_t address) {
  if (address >= 0x8000) {
    return cart.mapper->cpu_read(cart.mapper, address);
  }
  return 0xFF;
}