#include "apu.h"

// https://www.nesdev.org/wiki/APU_Length_Counter
static const uint8_t length_counter_table[32] = {
/*       |   0    1    2    3    4    5    6    7    8    9    A    B    C    D    E    F
---------+---------------------------------------------------------------- */
/*00-0F*/  0x0A,0xFE,0x14,0x02,0x28,0x04,0x50,0x06,0xA0,0x08,0x3C,0x0A,0x0E,0x0C,0x1A,0x0E,
/*10-1F*/  0x0C,0x10,0x18,0x12,0x30,0x14,0x60,0x16,0xC0,0x18,0x48,0x1A,0x10,0x1C,0x20,0x1E,
};

static inline void apu_update_irq_flag()
{
  apu.irq_flag = (apu.frame_interrupt || apu.dmc.irq_flag) ? 1u :00;
}

//0x4014用于OAM DMA，0x4016用于手柄
void apu_register_write(uint16_t addr, uint8_t data)
{
    addr = addr & 0xFF;
    switch(addr){
      case 0x0:  //apu.pulse1
        apu.pulse1.control = data;
        break;
      case 0x1:
        apu.pulse1.sweep_unit = data;
        apu.pulse1.sweep_reload = 1;
        break;
      case 0x2:
        apu.pulse1.timer_low = data;
        apu.pulse1.cur_period = (apu.pulse1.TTT << 8) | apu.pulse1.timer_low;
        break;
      case 0x3:
        //写入 $4003/$4007 会重新加载长度计数器，重启包络，并重置脉冲发生器的相位。
        //因为它会重置相位，像颤音这样的音乐效果应只写入低位周期寄存器，以避免相位重置咔哒噪声
        apu.pulse1.trigger = data;
        if(apu.pulse1_status){
          apu.pulse1.length_counter = length_counter_table[apu.pulse1.LLLLL];
        }
        apu.pulse1.cur_period = (apu.pulse1.TTT << 8) | apu.pulse1.timer_low;
        apu.pulse1.envelope_restart = 1;
        apu.pulse1.phase_acc = 0;
        break;
      case 0x4:  //apu.pulse2
        apu.pulse2.control = data;
        break;
      case 0x5:
        apu.pulse2.sweep_unit = data;
        apu.pulse2.sweep_reload = 1;
        break;
      case 0x6:
        apu.pulse2.timer_low = data;
        apu.pulse2.cur_period = (apu.pulse2.TTT << 8) | apu.pulse2.timer_low;
        break;
      case 0x7:
        apu.pulse2.trigger = data;
        if(apu.pulse2_status){
          apu.pulse2.length_counter = length_counter_table[apu.pulse2.LLLLL];
        }
        apu.pulse2.cur_period = (apu.pulse2.TTT << 8) | apu.pulse2.timer_low;
        apu.pulse2.envelope_restart = 1;
        apu.pulse2.phase_acc = 0;
        break;
      case 0x8:  //apu.triangle
        apu.triangle.control = data;
        break;
      case 0x9:  //unused
        break;
      case 0xA:
        apu.triangle.timer_low = data;
        apu.triangle.cur_period = apu.triangle.TTT <<8 | apu.triangle.timer_low;
        break;
      case 0xB:
        apu.triangle.trigger = data;
        if (apu.triangle_status)
        {
          apu.triangle.length_counter = length_counter_table[apu.triangle.LLLLL];
        }
        apu.triangle.cur_period = apu.triangle.TTT <<8 | apu.triangle.timer_low;
        apu.triangle.linear_restart = 1;
        break;
      case 0xC:  //apu.noise
        apu.noise.control = data;
        break;
      case 0xD:  //unused
        break;
      case 0xE:
        apu.noise.mode = data;
        break;
      case 0xF:
        apu.noise.len_counter = data;
        if (apu.noise_status)
        {
          apu.noise.length_counter = length_counter_table[apu.noise.LLLLL];
        }
        apu.noise.envelope_restart = 1;
        break;
      case 0x10:  //apu.dmc
        apu.dmc.control = data;
        break;
      case 0x11:
        apu.dmc.load_counter = data;
        break;
      case 0x12:
        apu.dmc.sample_addr = data;
        break;
      case 0x13:
        apu.dmc.sample_len = data;
        break;
      case 0x15:
        apu.master_control = data;
        // TODO: bit0-3 为 0 时清零对应通道 length counter
        // TODO: bit4 为 0 时停止 DMC
        break;
      case 0x17:
        apu.frame_counter = data;
        // TODO: 复位 Frame Counter（节拍归零，3 周期后触发第一拍）
        //写入会复位 Frame Counter__（节拍从头开始）。现在只存值，等实现 Frame Counter 时要补上复位逻辑。
        break;
      default:
        break;
    }
}


/*
NES APU的$4000-$4013 这些通道寄存器，CPU 写入后是读不回来的。真实硬件上读这些地址返回的总线开漏值（通常 0x00 或 0xFF）。
只有 $4015 是真正可读的，而且它返回的动态计算的状态，不是你存的 master_control。

$4000-$4013 读回寄存器值：真实 NES 上不存在这种行为。虽然不会导致游戏崩溃（游戏几乎不读这些地址），但不符合硬件行为，写书会误导读者。
$4015 读错了：你返回 master_control（写入值），但应该返回动态状态
*/

/*
$4015 读的正确语义
bit0: Pulse 1 的 length counter > 0
bit1: Pulse 2 的 length counter > 0
bit2: Triangle 的 length counter > 0
bit3: Noise 的 length counter > 0
bit4: DMC 还有字节要播放
bit5: 未使用（0）
bit6: DMC IRQ 标志
bit7: DMC IRQ 是否发生
*/

uint8_t apu_register_read_first(uint16_t addr)
{
  addr = addr & 0xFF;
  switch (addr)
  {
  case 0x15:
    return apu_read_status();
  default:
    return 0xFF;  //返回开漏值
  }
}

/*
$4015 读取 IF-D NT21 DMC 样本结束 IRQ 触发 (I)、帧计数器中断 (F)、DMC 样本播放活动 (D)、长度计数器 > 0 (N/T/2/1)  
N/T/2/1 如果对应的长度计数器没有通过到期或写入 0 停止，对应位就会返回 1。对于三角波通道，线性计数器的状态无关紧要。  
D 如果剩余的样本字节非零，则返回 1。  
读取此寄存器会清除帧计数器中断标志（但不会清除 DMC 中断标志）。  
如果中断标志在读取的同时被设置，它会读取为 1，但不会被清除。  
该寄存器是 CPU 内部的，因此读取时外部 CPU 数据总线是断开的。所以返回的值无法被卡带看到，因此该值不会影响开放总线。  
第 5 位是开放总线。因为读取 $4015 时外部总线是断开的，所以开放总线值来自上一次未读取 $4015 的周期。
*/
uint8_t apu_read_status()
{
  uint8_t status = 0;
  //等于1表示已经设置了，所以不清除。为0则会清除
  //if(apu.frame_counter & 0x40 ==0){
  //  apu.frame_counter & = 0xBF; //清除帧计数器中断标志
  //}
  if (apu.pulse1.length_counter > 0) status |= 0x01;
  if (apu.pulse2.length_counter > 0) status |= 0x02;
  if (apu.triangle.length_counter > 0) status |= 0x04;
  if (apu.noise.length_counter > 0) status |= 0x08;

  if (apu.dmc.bytes_remaining) status |= 0x10;

  if (apu.frame_interrupt) status |= 0x40;
  if (apu.dmc.irq_flag) status |= 0x80;

  apu.frame_interrupt = 0;
  apu.dmc.irq_flag = 0;
  apu_update_irq_flag();
}


/*
中断	来源	触发方式	你的代码字段
NMI	PPU（VBlank 开始）	不可屏蔽，CPU 必须响应	cpu.irq_nmi
IRQ	Mapper 或 APU	可屏蔽（受 I 标志控制）	cpu.irq_pending
RESET	上电/复位按钮	不可屏蔽	（初始化时处理）
关键点: IRQ 只有一个引脚，但有两个来源（Mapper 和 APU）。
它们在硬件上是**"线与"（wired-OR）**关系——任何一个拉低，CPU 就收到 IRQ。
所以你的 `cpu.irq_pending`是两个来源共享的，任何一个置 1，CPU 都会响应。

### 来源 1：Frame Counter IRQ（帧计数器中断）

__触发条件__：Frame Counter 在 __4-step 模式的第 4 拍__（最后一拍）时，如果 __IRQ inhibit flag 为 0__，就置位 Frame IRQ 标志。

__相关寄存器__：$4017 的 __bit6（IRQ inhibit）__

```javascript
$4017 bit6 = 0  → 允许 Frame IRQ（第 4 拍触发）
$4017 bit6 = 1  → 抑制 Frame IRQ（永不触发）
*/