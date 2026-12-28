#pragma once
#include "mapper.h"
#include "bus.h"

typedef struct Mapper000 {
	Mapper base;
} Mapper000;

Mapper000* mapper_000_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks);