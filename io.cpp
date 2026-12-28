#include "io.h"
#include "apu.h"

#include <Arduino.h>
#include <stdio.h>
//NES IO 读写

uint8_t io_read(uint16_t address) {
  if (address == 0x4015) {
    return apu_read_status();
  }

  uint8_t state = 0;
  if (address == 0x4016) {
    if (joypadd.mask != 0) {
      // 直接 1 << offset，取bit0开始
      state = (joypadd.joypad & (1 << (joypadd.offset & joypadd.mask))) ? 1 : 0;
      joypadd.offset++;
    } else {
      // strobe=1，固定返回A（bit0），offset不增加
      state = (joypadd.joypad & (1 << 0)) ? 1 : 0;
    }
  }
  return state;
}


void io_write(uint16_t address, uint8_t data) {
  // $4000-$4013、$4015、$4017 属于 APU；$4014 在 bus 中已走 OAM DMA
  if ((address >= 0x4000 && address <= 0x4013) || address == 0x4015 || address == 0x4017) {
    apu_register_write(address, data);
    return;
  }
  if (address == 0x4016) {
    joypadd.mask = (data & 1) ? 0x00 : 0x07;
    if (data & 1)
      joypadd.offset = 0;
  }
}

/*
Bit No. 15      14      13      12      11      10      9       8
        A1      B1      Select1 Start1  Up1     Down1   Left1   Right1 
Bit No. 7       6       5       4       3       2       1       0
        A2      B2      Select2 Start2  Up2     Down2   Left2   Right2 
*/