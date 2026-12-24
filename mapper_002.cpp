#include "mapper_002.h"
#include <stdlib.h>

int dirty = -1;

static uint8_t* prg_ptr[2];
static uint8_t* chr_ptr;

static uint8_t cpu_read(void* self, uint16_t addr) {
    Mapper002* m = (Mapper002*)self;

    if (addr < 0xC000)
    {
        return prg_ptr[0][addr - PRG_32K]; 
    }
    return prg_ptr[1][addr - 0xC000];
}

static bool cpu_write(void* self, uint16_t addr, uint32_t* mapped_addr, uint8_t data) {
    Mapper002* m = (Mapper002*)self;

    if (addr >= 0x8000) {
        if (m->base.chr_banks == 0) {
            *mapped_addr = addr & (m->base.prg_banks > 1 ? 0x7FFF : 0x3FFF);
            return true;
        }
    }
    return false;
}

static uint8_t ppu_read(void* self, uint16_t addr) {
    return chr_ptr[addr];
}

static bool ppu_write(void* self, uint16_t addr, uint32_t* mapped_addr) {
    Mapper002* m = (Mapper002*)self;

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

static void irq_trigger(void* self) {
}

static void register_write(void* self, uint16_t addr, uint8_t data){
    Mapper002* m = (Mapper002*)self;
    uint8_t prg_16k = m->base.cart->prg_rom_size / PRG_16K;  // 16K PRG bank 数
    uint8_t prg_bank_num = (data & 0xF) % prg_16k;  //提取低位字节
    /*
    if(dirty!=prg_bank_num)
    {
        dirty=prg_bank_num;
        memcpy(cpu_prg_rom, cart.prg_rom + (dirty * 0x4000), 0x4000);
    }
    */
    //memcpy(cpu_prg_rom, cart.prg_rom + (prg_bank_num * 0x4000), 0x4000);
    prg_ptr[0] = cart.prg_rom + (prg_bank_num * PRG_16K);
    m->prg_bank = prg_bank_num;
    //printf("hahha\n");
}

/*
mapper2非常简单
CPU $8000-$BFFF: 16 KB switchable PRG ROM bank
CPU $C000-$FFFF: 16 KB PRG ROM bank, fixed to the last bank
只有一块是变动的单位是16K
*/
/* 契约：本函数写 1 字节，容量台账与 static_assert 见 save.h NES_MAPPER_STATE_CAP */
static void mapper_002_save(void* self, uint8_t* data){
    Mapper002* m = (Mapper002*)self;
    data[0] = m->prg_bank;
}

static void mapper_002_restore(void* self, uint8_t* data){
    Mapper002* m = (Mapper002*)self;
    m->prg_bank = data[0];
    prg_ptr[0] = cart.prg_rom + (m->prg_bank * PRG_16K);
}

static void mapper_002_destroy(void* self){
    Mapper002* m = (Mapper002*)self;
    free(m);
}
// ========== 构造函数 ==========


Mapper002* mapper_002_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks) {
    Mapper002* m = (Mapper002*)malloc(sizeof(Mapper002));
    if (!m) return NULL;

    // 【方案1】直接填充函数指针，替代 vtable 间接层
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
    m->base.mapper_save = mapper_002_save;
    m->base.mapper_restore = mapper_002_restore;
    m->base.mapper_destroy = mapper_002_destroy;
    //m->base.cart = cart;
    m->base.prg_banks = prg_banks;
    m->base.chr_banks = chr_banks;
    m->base.prg_ram_protect = 0;
    
    m->base.cart = cart;
    
    //ppu_copy(0x0000, cart->chr_rom, 0x2000);
    //mapper2最主要的就是切换prg，默认先把0给0x8000-BFFF,之后来回切换
    //0xC000-0xFFFF,一定是最后一个bank
    printf("...............%d\n", prg_banks);
    //memcpy(cpu_prg_rom, cart->prg_rom, 0x4000);
    //memcpy(cpu_prg_rom + 0x4000, cart->prg_rom + ((prg_banks-1) * 0x4000), 0x4000);
    prg_ptr[0] = cart->prg_rom;
    prg_ptr[1] = cart->prg_rom + ((prg_banks-1) * PRG_16K);
    m->prg_bank = 0;
    chr_ptr = chr_rom_flag ? cart->chr_rom : nullptr;
    return m;
}