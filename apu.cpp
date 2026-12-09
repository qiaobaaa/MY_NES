#include "apu.h"

void apu_register_write(uint16_t addr, uint8_t data)
{
    addr = addr & 0xFF;
    switch(addr){
      case 0:
        apu.pulse1.control = data;
        break;
      case 1:
        apu.pulse1.sweep_unit = data;
        break;
      case 2:
        apu.pulse1.timer_low = data;
        break;
      case 3:
        apu.pulse1.trigger = data;
        break;
    }
}

uint8_t apu_register_read(uint16_t addr, uint8_t data)
{

  return 1;
}