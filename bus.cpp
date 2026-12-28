#include "bus.h"

uint8_t interal_ram[0x0800];  // 0000 ~ 07FF
uint8_t save_ram[0x2000];     // 6000 ~ 7FFF

uint8_t open_buss;

uint8_t apu_dmc_read(uint16_t address) {
  if (address >= 0x8000) {
    return cart.mapper->cpu_read(cart.mapper, address);
  }
  return 0xFF;
}