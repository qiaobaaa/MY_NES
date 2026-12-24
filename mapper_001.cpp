#include "mapper_001.h"
#include <stdlib.h>

static uint8_t* prg_ptr[2];
static uint8_t* chr_ptr[2];

static uint8_t cpu_read(void* self, uint16_t addr) {
  Mapper001* m = (Mapper001*)self;

  if (addr<0xC000)
  {
    return prg_ptr[0][addr - 0x8000];
  }
  return prg_ptr[1][addr - 0xC000];
}

static bool cpu_write(void* self, uint16_t addr, uint32_t* mapped_addr, uint8_t data) {
  Mapper001* m = (Mapper001*)self;
  return true;
}

static uint8_t ppu_read(void* self, uint16_t addr) {
  if (addr < 0x1000)
  {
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

static inline uint16_t chr_4k_bank(){
  return cart.chr_rom_size ? cart.chr_rom_size / CHR_4K : 1;
}

static inline uint16_t chr_8k_bank(){
  return cart.chr_rom_size ? cart.chr_rom_size / CHR_8K : 1;
}

static inline uint8_t prg_16k_bank(){
  return cart.prg_rom_size ? cart.prg_rom_size / PRG_16K : 1;
}

static inline uint8_t prg_32k_bank(){
  uint8_t result = cart.prg_rom_size ? cart.prg_rom_size / PRG_32K : 1;
  return result ? result : 1;  // 16KB PRG 卡时商为 0，兜成 1
}

static void chr_bank0(Mapper001* m, uint8_t result) {
  if(!chr_rom_flag) return;
  uint8_t chr_num = result & 0x1F;
  if (m->C)
  {
    //...memcpy(ppu.ram, cart.chr_rom + chr_num * 0x1000, 0x1000);
    uint16_t chr_4k = chr_4k_bank();
    chr_num = chr_num % chr_4k;
    chr_ptr[0] = cart.chr_rom + chr_num * CHR_4K;
    m->chr_bank0 = chr_num;
  }else
  {
    uint16_t chr_8k = chr_8k_bank();
    chr_num = (chr_num >> 1) % chr_8k;
    //memcpy(ppu.ram, cart.chr_rom + chr_num * 0x2000, 0x2000);
    chr_ptr[0] = cart.chr_rom + chr_num * CHR_8K;
    chr_ptr[1] = chr_ptr[0] + CHR_4K;

    m->chr_bank0 = chr_num *2 ;
    m->chr_bank1 = m->chr_bank0 + 1;
  }
}

static void chr_bank1(Mapper001* m, uint8_t result) {
   if(!chr_rom_flag) return;
   if (m->C == 0){
     return;
   }

   uint16_t chr_4k = chr_4k_bank(); 
   result = (result & 0x1F) % chr_4k;
   //Select 4 KiB CHR bank at PPU $1000 (ignored in 8 KiB mode)
   //memcpy(ppu.ram + 0x1000, cart.chr_rom + result * 0x1000, 0x1000);
   chr_ptr[1] = cart.chr_rom + result * CHR_4K;

   m->chr_bank1 = result;
}

static void prg_bank(Mapper001* m, uint8_t result) {
  
  uint8_t prg_num = result & 0x0F;

//dirtyy = prg_num;
  //交换整个32k prg, 放弃低位也就是bit0
  if (m->P == 0 || m->P == 1)
  {
    uint8_t prg_32k = prg_32k_bank();
    prg_num = (prg_num >> 1) % prg_32k;
    //uint32_t start = micros();
    //memcpy(cpu_prg_rom, cart.prg_rom + 0x8000 * prg_num, 0x8000);
    //。。。pprg_rom[0] = cart.prg_rom  + 0x8000 * prg_num;
    //。。。pprg_rom[1] = pprg_rom[0] + 0x4000;
    prg_ptr[0] = cart.prg_rom  + PRG_32K * prg_num;
    prg_ptr[1] = prg_ptr[0] + PRG_16K;

    m->prg_bank0 = prg_num * 2;
    m->prg_bank1 = m->prg_bank0 + 1;
    //start = micros() - start;
    //printf("32kb memcpy %u\n", start);
  }else if(m->P == 2){
    uint8_t prg_16k = prg_16k_bank();
    prg_num = prg_num % prg_16k;
    //2: fix first bank at $8000 and switch 16 KiB bank at $C000
    //uint32_t start = micros();
    //memcpy(cpu_prg_rom, cart.prg_rom, 0x4000);
    //....pprg_rom[0] = cart.prg_rom;
    prg_ptr[0] = cart.prg_rom;
    //uint32_t start = micros();
    //memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + 0x4000 * prg_num, 0x4000);
    //。。。。pprg_rom[1] = cart.prg_rom + 0x4000 * prg_num;
    prg_ptr[1] = cart.prg_rom + prg_num * PRG_16K;

    m->prg_bank0 = 0;
    m->prg_bank1 = prg_num;
    count+=2;
    //start = micros() - start;
    //m_time += start;
    //printf("......111   16kb memcpy %u\n", start);
  }else if(m->P == 3){
    uint8_t prg_16k = prg_16k_bank();
    prg_num = prg_num % prg_16k;
    //3: fix last bank at $C000 and switch 16 KiB bank at $8000
    //uint32_t start = micros();
    //memcpy(cpu_prg_rom, cart.prg_rom + 0x4000 * prg_num, 0x4000);
    //.....pprg_rom[0] = cart.prg_rom + 0x4000 * prg_num;
    prg_ptr[0] = cart.prg_rom + prg_num * PRG_16K;
    //start = micros() - start;
    //printf("......222   16kb memcpy %u\n", start);
    //memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + (m->base.prg_banks-1) * 0x4000, 0x4000);
    //....pprg_rom[1] = cart.prg_rom + (m->base.prg_banks-1) * 0x4000;
    prg_ptr[1] = cart.prg_rom + (m->base.prg_banks-1) * PRG_16K;

    m->prg_bank0 = prg_num;
    m->prg_bank1 = m->base.prg_banks-1;
    count+=2;
    //start = micros() - start;
    //m_time += start;
  }
  
}
/*
static void apply_control(Mapper001* m) {
  if (m->M==0)
  {
    ppu_set_mirroring(2);
  }else if (m->M==1)
  {
    ppu_set_mirroring(3);
  }else if (m->M==2)
  {
    ppu_set_mirroring(1);
  }else if (m->M==3)
  {
    ppu_set_mirroring(0);
  }
  
  //因为已知一定是PP一定是3，也就是fix last bank at $C000 and switch 16 KiB bank at $8000
  uint32_t start = micros();
  memcpy(cpu_prg_rom, cart.prg_rom, 0x4000);
  start = micros() - start;
  printf("16kb memcpy %u\n", start);
  memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + (m->base.prg_banks-1) * 0x4000, 0x4000);
}
*/
static void apply_control_restore(Mapper001* m) {
  if (m->M==0){
    ppu_set_mirroring(2);
  }else if (m->M==1){
    ppu_set_mirroring(3);
  }else if (m->M==2){
    ppu_set_mirroring(1);
  }else if (m->M==3){
    ppu_set_mirroring(0);
  }
}

static void control(Mapper001* m, uint8_t result) {
  m->control = result;
  //printf("mapper1 set mirror %d %d\n",ppu.mirror_type, result);
  apply_control_restore(m);
  prg_bank(m, m->prg_reg);
  chr_bank0(m, m->chr0_reg);
  chr_bank1(m, m->chr1_reg);

  //fix first bank at $8000 and switch 16 KiB bank at $C000
  /*
  if (m->P == 0 || m->P ==1)
  {
    prg_ptr[0] = cart.prg_rom  + PRG_32K * ((m->prg_reg & 0x0F)>>1);
    prg_ptr[1] = prg_ptr[0] + PRG_16K;
    
    m->prg_bank0 = ((m->prg_reg & 0x0F)>>1) * 2;
    m->prg_bank1 = m->prg_bank0 + 1;
  }
  
  if (m->P == 2)
  {
    prg_ptr[1] = cart.prg_rom + (m->prg_reg & 0x0F) * PRG_16K;
    prg_ptr[0] = cart.prg_rom;

    m->prg_bank0 = 0;
    m->prg_bank1 = m->prg_reg & 0x0F;
  }
  //fix last bank at $C000 and switch 16 KiB bank at $8000
  if (m->P == 3)
  {
    prg_ptr[1] = cart.prg_rom + (m->base.prg_banks-1) * PRG_16K;
    prg_ptr[0] = cart.prg_rom + (m->prg_reg & 0x0F) * PRG_16K;

    m->prg_bank0 = m->prg_reg & 0x0F;
    m->prg_bank1 = m->base.prg_banks-1;
  }

  if(!chr_rom_flag) return;
  if (m->C)
  {
    chr_ptr[0] = cart.chr_rom + (m->chr0_reg & 0x1F) * CHR_4K;
    chr_ptr[1] = cart.chr_rom + (m->chr1_reg & 0x1F) * CHR_4K;

    m->chr_bank0 = m->chr0_reg & 0x1F;
    m->chr_bank1 = m->chr1_reg & 0x1F;
  }
  else
  {
    chr_ptr[0] = cart.chr_rom + ((m->chr0_reg & 0x1F)>>1) * CHR_8K;
    chr_ptr[1] = chr_ptr[0] + CHR_4K;

    m->chr_bank0 = ((m->chr0_reg & 0x1F)>>1) *2 ;
    m->chr_bank1 = m->chr_bank0 + 1;
  }
  */
}

static void apply_control(Mapper001* m) {
  //apply_control_restore(m);
  //因为已知一定是PP一定是3，也就是fix last bank at $C000 and switch 16 KiB bank at $8000
 // uint32_t start = micros();
  //memcpy(cpu_prg_rom, cart.prg_rom, 0x4000);
  //.......pprg_rom[0] = cart.prg_rom;
  /*
  prg_ptr[0] = cart.prg_rom;
  //start = micros() - start;
  //printf("16kb memcpy %u %p %p  %p\n", start, pprg_rom[0], pprg_rom[1], cart.prg_rom);
  //memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + (m->base.prg_banks-1) * 0x4000, 0x4000);
  //..... pprg_rom[1] = cart.prg_rom + (m->base.prg_banks-1) * 0x4000;
  prg_ptr[1] = cart.prg_rom + (m->base.prg_banks-1) * PRG_16K;

  m->prg_bank0 = 0;
  m->prg_bank1 = (uint8_t)(m->base.prg_banks - 1);
  */
  control(m, m->control);
 // printf("16kb memcpy %u %p %p  %p\n", start, pprg_rom[0], pprg_rom[1], cart.prg_rom);
}

/*
static void prg_bank(Mapper001* m, uint8_t result) {
  
  uint8_t prg_num = result & 0x0F;
if(dirtyy == prg_num)
{
   return ;
}
dirtyy = prg_num;
  //交换整个32k prg, 放弃低位也就是bit0
  if (m->P == 0 || m->P == 1)
  {
    prg_num = prg_num >> 1;
    //uint32_t start = micros();
    memcpy(cpu_prg_rom, cart.prg_rom + 0x8000 * prg_num, 0x8000);
    //start = micros() - start;
    //printf("32kb memcpy %u\n", start);
  }else if(m->P == 2){
    //2: fix first bank at $8000 and switch 16 KiB bank at $C000
    uint32_t start = micros();
    memcpy(cpu_prg_rom, cart.prg_rom, 0x4000);
    //uint32_t start = micros();
    memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + 0x4000 * prg_num, 0x4000);
    count+=2;
    start = micros() - start;
    m_time += start;
    //printf("......111   16kb memcpy %u\n", start);
  }else if(m->P == 3){
    //3: fix last bank at $C000 and switch 16 KiB bank at $8000
    uint32_t start = micros();
    memcpy(cpu_prg_rom, cart.prg_rom + 0x4000 * prg_num, 0x4000);
    //start = micros() - start;
    //printf("......222   16kb memcpy %u\n", start);
    memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + (m->base.prg_banks-1) * 0x4000, 0x4000);
    count+=2;
    start = micros() - start;
    m_time += start;
  }
  
}
*/

/*
每取一次操作码就清零 → nes_cpu.c:1610 write_burst = 0;
每次 nes_write_cpu 就 +1 → nes_cpu.c:239 write_burst++;

唯一的例外：data & 0x80（bit7=1 的复位写）永不丢弃，
所以 nes_mapper1.c:218 的条件是 (data & 0x80) == 0 && write_burst > 1——两个条件同时成立才丢。
*/
static void register_write(void* self, uint16_t addr, uint8_t data) {
  Mapper001* m = (Mapper001*)self;

  if (!(data & 0x80) && cpu.write_burst > 1) return;   // 连续拍写，丢弃
  
  //这个区间会重置移位寄存器，也就是bit7是1会进行重置  0x80~0xFF
  if (data & 0x80) {
    m->shift_register = SHIFT_FLAG;     //使用哨兵符合原始结构     
    m->control |= CONTROL_VALUE;             //硬件是 OR：保留 M（镜像）和 C（CHR 8K/4K），只把 P 强制成 3。
    apply_control(m);
    return;
  }
   
  uint8_t finished = m->shift_register & 0x01; //第五次bit0才会是1
  //游戏逻辑天然会计数不需要去纠结到底是第几次
  m->shift_register = (uint8_t)((m->shift_register >> 1) | ((data & 1) << 4));
  
  if (!finished) return;
  
    uint8_t result = m->shift_register;

    //第五次写入完成后重置，第五次只会重置移位寄存器和计数器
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
  
  /*
  if (m->write_record < 4) {
    uint8_t bit0 = data & 0x01;
    (m->shift_register >> m->write_record) |= (bit0 << (4 -m->write_record));
    m->write_record++;
  } else {
    uint8_t result = m->shift_register;
    uint8_t bit0 = data & 0x01;
    result |= bit0 << (4- m->write_record);

    //第五次写入完成后重置，第五次只会重置移位寄存器和计数器
    m->shift_register = SHIFT_FLAG;
    m->write_record = 0;
    //m->control = 0x0C;

    uint8_t select = (addr >> 13) & 0x03;
    switch (select) {
      case 0:  //Control (internal, $8000-$9FFF)
        control(m, result);
        break;
      case 1:  //CHR bank 0 (internal, $A000-$BFFF)
        chr_bank0(m, result);
        break;
      case 2:  //CHR bank 1 (internal, $C000-$DFFF)
        chr_bank1(m, result);
        break;
      case 3:  //PRG bank (internal, $E000-$FFFF)
        prg_bank(m, result);
        break;
      default:
        break;
    }
  }
  */  
}

static void irq_trigger(void* self) {
}

/* 契约：本函数写 9 字节，容量台账与 static_assert 见 save.h NES_MAPPER_STATE_CAP */
static void mapper_001_save(void* self, uint8_t* data)
{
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
*/
static void mapper_001_restore(void* self, uint8_t* data)
{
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

static void mapper_001_destroy(void* self){
    Mapper001* m = (Mapper001*)self;
    free(m);
}
// ========== 构造函数 ==========


Mapper001* mapper_001_create(Cartridge* cart, uint8_t prg_banks, uint8_t chr_banks) {
  Mapper001* m = (Mapper001*)malloc(sizeof(Mapper001));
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
  m->base.mapper_save = mapper_001_save;
  m->base.mapper_restore = mapper_001_restore;
  m->base.mapper_destroy = mapper_001_destroy;
  //m->base.cart = cart;
  m->base.prg_banks = prg_banks;
  m->base.chr_banks = chr_banks;
  m->base.prg_ram_protect = 0;

  m->base.cart = cart;

  m->shift_register = SHIFT_FLAG;
  m->control = CONTROL_VALUE;
  //m->chr_bank0 = 0;
  //m->chr_bank1 = 0;
  //m->prg_bank = 0;
  m->prg_reg = 0;   m->chr0_reg = 0;   m->chr1_reg = 0;
  apply_control(m);

  //.........   pprg_rom[0] = cart->prg_rom;
  //start = micros() - start;
  //printf("16kb memcpy %u\n", start);
  //memcpy(cpu_prg_rom + 0x4000, cart.prg_rom + (m->base.prg_banks-1) * 0x4000, 0x4000);
  //........  pprg_rom[1] = cart->prg_rom + (m->base.prg_banks-1) * 0x4000;
  //上电默认初始把第一个chr给ppu，块级别是8k
  //memcpy(ppu.ram, cart->chr_rom, 0x2000);
  
  //....... if(chr_rom_flag) ppu_copy(0x0000, cart->chr_rom, 0x2000);
  //mapper2最主要的就是切换prg，默认先把0给0x8000-BFFF,之后来回切换
  //0xC000-0xFFFF,一定是最后一个bank
  printf("...............%d   %p  %p  %p\n", prg_banks,  pprg_rom[0],pprg_rom[1], cart->prg_rom);
  //memcpy(cpu_prg_rom, cart->prg_rom, 0x4000);
  //memcpy(cpu_prg_rom + 0x4000, cart->prg_rom + ((prg_banks-1) * 0x4000), 0x4000);
  m->chr_bank0 = 0;
  m->chr_bank1 = 1;

  chr_ptr[0] = chr_rom_flag ? cart->chr_rom : nullptr;
  chr_ptr[1] = chr_rom_flag ? (cart->chr_rom + CHR_4K) : nullptr;
  return m;
}