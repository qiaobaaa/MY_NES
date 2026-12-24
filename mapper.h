#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cartridge.h"
#include "ppu.h"

#define MAPPER_COUNT 5 // 项目中有 5 种 Mapper (0,1,2,3,4)

#define PRG_8K 0x2000
#define PRG_16K 0x4000
#define PRG_32K 0x8000

#define CHR_1K 0x400
#define CHR_2K 0x800
#define CHR_4K 0x1000
#define CHR_8K 0x2000

extern bool chr_rom_flag;
// ========== 具体 Mapper 头文件包含 ==========
//#include "mapper_000.h"

// 前向声明
typedef struct Cartridge Cartridge;

// 镜像模式
typedef enum {
	MIRROR_HORIZONTAL,
	MIRROR_VERTICAL,
	MIRROR_ONESCREEN_LO,
	MIRROR_ONESCREEN_HI,
	MIRROR_HARDWARE,
} MirrorMode;

// Mapper 函数指针类型
typedef uint8_t (mapper_cpu_read_fn)(void* mapper, uint16_t addr);
typedef bool (mapper_cpu_write_fn)(void* mapper, uint16_t addr, uint32_t* mapped_addr, uint8_t data);
typedef uint8_t (mapper_ppu_read_fn)(void* mapper, uint16_t addr);
typedef bool (mapper_ppu_write_fn)(void* mapper, uint16_t addr, uint32_t* mapped_addr);
typedef void (mapper_reset_fn)(void* mapper);
typedef MirrorMode(mapper_mirror_fn)(void* mapper);
typedef bool (mapper_irq_state_fn)(void* mapper);
typedef void (mapper_irq_clear_fn)(void* mapper);
typedef void (mapper_scanline_fn)(void* mapper);
typedef void (mapper_register_write_fn)(void* mapper, uint16_t addr, uint8_t data);
typedef void (mapper_irq_trigger_fn)(void* mapper);

typedef void (mapper_save_fn)(void* mapper, uint8_t* data);
typedef void (mapper_restore_fn)(void* mapper, uint8_t* data);
typedef void (mapper_destroy_fn)(void* mapper);
// 虚函数表（保留类型定义，供下方注释块参考；方案1 已改为直接函数指针）
typedef struct MapperVTable {
	mapper_cpu_read_fn* cpu_read;
	mapper_cpu_write_fn* cpu_write;
	mapper_ppu_read_fn* ppu_read;
	mapper_ppu_write_fn* ppu_write;
	mapper_reset_fn* reset;
	mapper_mirror_fn* mirror;
	mapper_irq_state_fn* irq_state;
	mapper_irq_clear_fn* irq_clear;
	mapper_scanline_fn* scanline;
	mapper_register_write_fn* register_write;
	mapper_irq_trigger_fn* irq_trigger;
} MapperVTable;

// 基础 Mapper 结构体

// 【方案1 优化】把 vtable 的函数指针直接内联进结构体，省掉一次内存读 + 一次间接跳转。
// 调用点从 cart.mapper->vtable->cpu_read(...) 改为 cart.mapper->cpu_read(...)。
typedef struct Mapper {

	// 直接函数指针（替代 vtable 间接层）
	mapper_cpu_read_fn* cpu_read;
	mapper_cpu_write_fn* cpu_write;
	mapper_ppu_read_fn* ppu_read;
	mapper_ppu_write_fn* ppu_write;
	mapper_reset_fn* reset;
	mapper_mirror_fn* mirror;
	mapper_irq_state_fn* irq_state;
	mapper_irq_clear_fn* irq_clear;
	mapper_scanline_fn* scanline;
	mapper_register_write_fn* register_write;
	mapper_irq_trigger_fn* irq_trigger;

	mapper_save_fn* mapper_save;
	mapper_restore_fn* mapper_restore;
	mapper_destroy_fn* mapper_destroy;

	Cartridge* cart;             // 持有 Cartridge 引用
	uint8_t prg_banks;           // PRG ROM bank 数量
	uint8_t chr_banks;           // CHR ROM bank 数量
	uint8_t prg_ram_protect;
} Mapper;