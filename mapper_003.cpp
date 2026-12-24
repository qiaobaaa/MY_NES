#include "mapper_003.h"
#include <stdlib.h>

static uint8_t* prg_ptr;
static uint8_t* chr_ptr;

static uint8_t cpu_read(void* self, uint16_t addr) {
    Mapper003* m = (Mapper003*)self;

    return prg_ptr[addr - PRG_32K];
}

static bool cpu_write(void* self, uint16_t addr, uint32_t* mapped_addr, uint8_t data) {
    Mapper003* m = (Mapper003*)self;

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
    Mapper003* m = (Mapper003*)self;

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

static void register_write(void* self, uint16_t addr, uint8_t data){
    Mapper003* m = (Mapper003*)self;
    // 8K CHR bank数，判断是为了chr_rom_size = 0除数为0的数学错误
    uint8_t chr_8k = m->base.cart->chr_rom_size ? m->base.cart->chr_rom_size / CHR_8K : 1;  
    uint8_t chr_bank_num = (data & 0x3) % chr_8k;  //提取低位字节两位
    
    //memcpy(ppu.ram, cart.chr_rom + chr_bank_num * 0x2000, 0x2000);
    chr_ptr = cart.chr_rom + chr_bank_num * CHR_8K;
    m->chr_bank = chr_bank_num;
    //memcpy(cpu_prg_rom, cart.prg_rom + (prg_bank_num * 0x4000), 0x4000);
    //printf("hahha\n");
}

static void irq_trigger(void* self) {
}

/*
mapper3也是非常简单，只有chr指针的变化，单位是8k
*/
/* 契约：本函数写 1 字节，容量台账与 static_assert 见 save.h NES_MAPPER_STATE_CAP */
static void mapper_003_save(void* self, uint8_t* data){
    Mapper003* m = (Mapper003*)self;
    data[0] = m->chr_bank;
}

static void mapper_003_restore(void* self, uint8_t* data){
    Mapper003* m = (Mapper003*)self;
    m->chr_bank = data[0];
    chr_ptr = chr_rom_flag ? cart.chr_rom + (m->chr_bank * CHR_8K) : nullptr;
}

static void mapper_003_destroy(void* self){
    Mapper003* m = (Mapper003*)self;
    free(m);
}
// ========== 构造函数 ==========


Mapper003* mapper_003_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks) {
    Mapper003* m = (Mapper003*)malloc(sizeof(Mapper003));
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
    m->base.mapper_save = mapper_003_save;
    m->base.mapper_restore = mapper_003_restore;
    m->base.mapper_destroy = mapper_003_destroy;
    //m->base.cart = cart;
    m->base.prg_banks = prg_banks;
    m->base.chr_banks = chr_banks;
    m->base.prg_ram_protect = 0;
    
    m->base.cart = cart;
    
    //ppu_copy(0x0000, cart->chr_rom, 0x2000);
    //mapper2最主要的就是切换prg，默认先把0给0x8000-BFFF,之后来回切换
    //0xC000-0xFFFF,一定是最后一个bank
    printf("...............%d\n", prg_banks);
    
    /*
    if (prg_banks == 1)
    {
        memcpy(cpu_prg_rom, cart->prg_rom, 0x4000);
    }
    else if (prg_banks == 2)
    {
        memcpy(cpu_prg_rom, cart->prg_rom, 0x8000);
    }
    */
    prg_ptr = cart->prg_rom;
    //把第一个chr给ppu，块级别是8k
    //memcpy(ppu.ram, cart->chr_rom, 0x2000);
    chr_ptr = chr_rom_flag ? cart->chr_rom : nullptr;
    m ->chr_bank = 0;
    //memcpy(cpu_prg_rom + 0x4000, cart->prg_rom + ((prg_banks-1) * 0x4000), 0x4000);
    return m;
}
