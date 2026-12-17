#include "apu.h"
#include <string.h>
#include <stdio.h>
#include <ESP_I2S.h>

// I2S 引脚与 i2s_example 保持一致（该工程已确认发声正常）
#define APU_I2S_BCLK 14
#define APU_I2S_LRC  15
#define APU_I2S_DIN  13

static I2SClass apu_i2s;
static bool apu_i2s_ok = false;
static int16_t apu_i2s_buf[SAMPLES_PER_FRAME_MAX * 2];  // 16bit 立体声：L/R 交错，尺寸按上限 800 固定分配

static uint8_t apu_audio_seg = 0;                    // 音频分段计数器(0~3)，独立于 frame counter
// —— 可变帧长状态：每帧仅在帧首(seg==0)计算一次，四次分段共享同一个 N ——
static uint16_t apu_frame_n = SAMPLES_INT;           // 本帧产出样本数(798 或 799)
static uint32_t apu_n_frac  = 0;                     // 千分位小数累加器(Bresenham，与 113/113/114 同款)

// https://www.nesdev.org/wiki/APU_Length_Counter
static const uint8_t length_counter_table[32] = {
/*       |   0    1    2    3    4    5    6    7    8    9    A    B    C    D    E    F
---------+---------------------------------------------------------------- */
/*00-0F*/  0x0A,0xFE,0x14,0x02,0x28,0x04,0x50,0x06,0xA0,0x08,0x3C,0x0A,0x0E,0x0C,0x1A,0x0E,
/*10-1F*/  0x0C,0x10,0x18,0x12,0x30,0x14,0x60,0x16,0xC0,0x18,0x48,0x1A,0x10,0x1C,0x20,0x1E,
};

static const uint8_t apu_pulse_wave[4][8] = {
    {0, 1, 0, 0, 0, 0, 0, 0},
    {0, 1, 1, 0, 0, 0, 0, 0},
    {0, 1, 1, 1, 1, 0, 0, 0},
    {1, 0, 0, 1, 1, 1, 1, 1}
};

static const uint8_t apu_triangle_wave[32] = {
    15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
};

// https://www.nesdev.org/wiki/APU_Noise#Timer_period_lookup_table_(NTSC)
static const uint16_t noise_period_table[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068
};


void apu_init()
{
  memset(&apu, 0, sizeof(apu));
  apu_audio_seg = 0;
  apu_frame_n   = SAMPLES_INT;  // 可变帧长累加器一并复位，避免切换游戏残留相位残差
  apu_n_frac    = 0;

  apu.status = 0;
  apu.noise.lfsr = 1;
}

void apu_audio_init()
{
  apu_i2s.setPins(APU_I2S_BCLK, APU_I2S_LRC, APU_I2S_DIN);  // bclk, ws, dout
  apu_i2s_ok = apu_i2s.begin(I2S_MODE_STD, NES_APU_SAMPLE_RATE,
                             I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  if (!apu_i2s_ok) {
    printf("APU I2S begin() failed, err=%d\n", apu_i2s.lastError());
    return;
  }
  printf("APU I2S ok: fs=%u, BCLK=%d, LRC=%d, DIN=%d\n",
         (unsigned)NES_APU_SAMPLE_RATE, APU_I2S_BCLK, APU_I2S_LRC, APU_I2S_DIN);
}

// 关闭 I2S 外设有两个用途：
// 1) 退出游戏回菜单时释放 I2S 时钟，让 BCLK/LRC/DIN 三根线停止翻转——
//    SDMMC 与 I2S 同走 GDMA/同一电源轨，大 DMA 读盘(SD)与 I2S 时钟同时活跃时
//    曾观测到 sdmmc_send_cmd 0x109(超时)/栈损坏，回菜单后先关音频可显著降概率。
// 2) 释放 I2S 占用的 DMA 描述符，给下一次 heap_caps_malloc 让出内存。
void apu_audio_deinit()
{
  if (!apu_i2s_ok) {
    return;
  }
  apu_i2s.end();        // Arduino ESP32 I2SClass::end() 停止外设并释放通道
  apu_i2s_ok = false;   // 之后 apu_i2s_output() 因本标志为 false 自动变为空操作
  apu_audio_seg = 0;    // 分段状态复位，下次 init 从头开始
  apu_frame_n   = SAMPLES_INT;
  apu_n_frac    = 0;
}

// 把一份 sample_buffer 转成 16bit 立体声并写入 I2S
static void apu_i2s_output()
{
  if (!apu_i2s_ok) {
    return;
  }
  // sample_buffer 是 NES 混音后的无符号 8bit 值（两路方波最大约 58）
  // 左移 10 位放大到 16bit 量程：单路音量15时 28*1024=28672
  // 循环上界用本帧实际样本数 apu_frame_n(798/799)，不再用固定宏
  for (uint16_t i = 0; i < apu_frame_n; i++)
  {
    //int32_t s = (int32_t)apu.sample_buffer[i] << 10;
    int32_t s = (int32_t)apu.sample_buffer[i] << 8;
    if (s > 32767) {
      s = 32767;
    }
    apu_i2s_buf[2 * i]     = (int16_t)s;  // L
    apu_i2s_buf[2 * i + 1] = (int16_t)s;  // R
  }

  // 写入长度 = 本帧样本数 × 2声道 × 2字节(16bit)，不能再写 sizeof(apu_i2s_buf)：
  // 那是按上限 800 算的 3200 字节，N=798 的帧会把尾部 2 个上帧残留样本发出去
  const size_t bytes = (size_t)apu_frame_n * 4;
  size_t w = apu_i2s.write((const uint8_t *)apu_i2s_buf, bytes);
  if (w != bytes) {
    static uint32_t err_cnt = 0;
    if ((err_cnt++ & 0xFF) == 0) {
      printf("APU I2S short write %u/%u err=%d\n",
             (unsigned)w, (unsigned)bytes, apu_i2s.lastError());
    }
  }
}

static inline void apu_update_irq_flag()
{
  apu.irq_flag = (apu.frame_interrupt || apu.dmc_interrupt) ? 1u :00;
}

void update_pulse1_envelope()
{
  //再写入$4003的时候会置1 apu.pulse1.envelope_restart = 1
  if (apu.pulse1.envelope_restart)  //触发时置1
  {
    apu.pulse1.env_decay = 15;  //音量重置为最大
    apu.pulse1.env_divider = apu.pulse1.VVVV;  //重置分频器
    apu.pulse1.envelope_restart = 0;
  }
  else if (apu.pulse1.env_divider)  //相当于就是apu.pulse1.env_divider>0
  {
    apu.pulse1.env_divider--;
  }
  else
  {
    apu.pulse1.env_divider = apu.pulse1.VVVV;
    if(apu.pulse1.env_decay)  //相当于apu.pulse1.env_decay>0
    {
      apu.pulse1.env_decay--;
    }
    else if (apu.pulse1.L)  //1=infinite play，循环标志   
    {
      apu.pulse1.env_decay = 15;  //一直持续为最大音量，不递减
    }
  }
}

void update_pulse2_envelope()
{
  //再写入$4007的时候会置1 apu.pulse2.envelope_restart = 1
  if (apu.pulse2.envelope_restart)  //触发时置1
  {
    apu.pulse2.env_decay = 15;  //音量重置为最大
    apu.pulse2.env_divider = apu.pulse2.VVVV;  //重置分频器
    apu.pulse2.envelope_restart = 0;
  }
  else if (apu.pulse2.env_divider)  //相当于就是apu.pulse2.env_divider>0
  {
    apu.pulse2.env_divider--;
  }
  else
  {
    apu.pulse2.env_divider = apu.pulse2.VVVV;
    if(apu.pulse2.env_decay)  //相当于apu.pulse2.env_decay>0
    {
      apu.pulse2.env_decay--;
    }
    else if(apu.pulse2.L)  //1=infinite play，循环标志   
    {
      apu.pulse2.env_decay = 15;  //一直持续为最大音量，不递减
    }
  }
}

void update_triangle_linear_counter()
{
  //写$4008会触发apu.triangle.linear_restart=1
  //只有三角波有 Linear Counter，脉冲和噪声没有。
  //为什么三角波需要它？
  //因为三角波没有 Envelope（三角波无音量控制）。所以三角波需要一个独立的时长控制器，这就是 Linear Counter
  if (apu.triangle.linear_restart)
  {
    apu.triangle.linear_counter = apu.triangle.RRRRRRR;
  }
  else if (apu.triangle.linear_counter > 0)
  {
    apu.triangle.linear_counter--;
  }
  if (!apu.triangle.C)
  {
    apu.triangle.linear_restart = 0;
  }
}

void update_noise_envelope()
{
  //再写入$400F的时候会置1 apu.noise.envelope_restart = 1
  if (apu.noise.envelope_restart)  //触发时置1
  {
    apu.noise.env_decay = 15;  //音量重置为最大
    apu.noise.env_divider = apu.noise.VVVV;  //重置分频器
    apu.noise.envelope_restart = 0;
  }
  else if (apu.noise.env_divider)  //相当于就是apu.pulse2.env_divider>0
  {
    apu.noise.env_divider--;
  }
  else
  {
    apu.noise.env_divider = apu.noise.VVVV;
    if(apu.noise.env_decay)  //相当于apu.pulse2.env_decay>0
    {
      apu.noise.env_decay--;
    }
    else if(apu.noise.L)  //1=infinite play，循环标志   
    {
      apu.noise.env_decay = 15;  //一直持续为最大音量，不递减
    }
  }
}

void update_envelope_and_linear_counter()
{
  update_pulse1_envelope();
  update_pulse2_envelope();
  update_triangle_linear_counter();
  update_noise_envelope();
}

//！！！！！！！！！！！！！，sweep有两个特别要注意的坑
//坑 1：扫频溢出静音： 扫频单元计算目标频率时，如果结果溢出（> 0x7FF），通道会被静音。这个溢出检测容易漏。
//坑 2：扫频的 Negate位Pulse 1 的 Negate 位是取反加一（补码，减少的时候)
//Pulse 2 的 Negate位取反（反码）。两个通道行为不同

void update_pulse1_sweep()
{
  if (apu.pulse1.sweep_divider == 0 && apu.pulse1.E && apu.pulse1.SSS != 0)
  {
    //方式A
    /*
    if (apu.pulse1.cur_period >=8 && apu.pulse1.cur_period <= 0x7FF)
    {
      if (apu.pulse1.N == 0)
      {
        apu.pulse1.cur_period = apu.pulse1.cur_period + (apu.pulse1.cur_period >> apu.pulse1.SSS);  //升高
      }
      else
      {
        apu.pulse1.cur_period = apu.pulse1.cur_period - (apu.pulse1.cur_period >> apu.pulse1.SSS) - 1;
      }
    }
    */
    //方式B
    uint32_t target = 0;
    if (apu.pulse1.N == 0)
    {
      target = apu.pulse1.cur_period + (apu.pulse1.cur_period >> apu.pulse1.SSS);  //升高
    }
    else
    {
      target = apu.pulse1.cur_period - (apu.pulse1.cur_period >> apu.pulse1.SSS) - 1;
    }

    if (target > 0x7FF || target < 8)
    {
      //静音，溢出保护
    }
    else
    {
      apu.pulse1.cur_period = target;
    }
  }

  //写$4001置1
  if (apu.pulse1.sweep_reload || apu.pulse1.sweep_divider == 0)
  {
    apu.pulse1.sweep_reload = 0;
    apu.pulse1.sweep_divider = apu.pulse1.PPP;
  }
  else
  {
    apu.pulse1.sweep_divider--;
  }
  
}

void update_pulse2_sweep()
{
  if (apu.pulse2.sweep_divider == 0 && apu.pulse2.E && apu.pulse2.SSS != 0)
  {
    //方式A
    /*
    if (apu.pulse2.cur_period >=8 && apu.pulse2.cur_period <= 0x7FF)
    {
      if (apu.pulse2.N == 0)
      {
        apu.pulse2.cur_period = apu.pulse2.cur_period + (apu.pulse2.cur_period >> apu.pulse2.SSS);  //升高
      }
      else
      {
        apu.pulse2.cur_period = apu.pulse2.cur_period - (apu.pulse2.cur_period >> apu.pulse2.SSS);
      }
    }
    */

    //方式B
    uint32_t target = 0;
    if (apu.pulse2.N == 0)
    {
      target = apu.pulse2.cur_period + (apu.pulse2.cur_period >> apu.pulse2.SSS);  //升高
    }
    else
    {
      target = apu.pulse2.cur_period - (apu.pulse2.cur_period >> apu.pulse2.SSS);
    }

    if (target > 0x7FF || target < 8)
    {
      //静音，溢出保护
    }
    else
    {
      apu.pulse2.cur_period = target;
    }
  }

  //写$4005置1
  if (apu.pulse2.sweep_reload || apu.pulse2.sweep_divider == 0)
  {
    apu.pulse2.sweep_reload = 0;
    apu.pulse2.sweep_divider = apu.pulse2.PPP;
  }
  else
  {
    apu.pulse2.sweep_divider--;
  }
}

void update_length_counter_and_sweep()
{
  //If 0, the length counter will run and the envelope will not repeat when it ends.
  if (!apu.pulse1.L && apu.pulse1.length_counter)
  {
    apu.pulse1.length_counter--;
  }
  if (!apu.pulse2.L && apu.pulse2.length_counter)
  {
    apu.pulse2.length_counter--;
  }
  if (!apu.triangle.C && apu.triangle.length_counter)
  {
    apu.triangle.length_counter--;
  }
  if (!apu.noise.L && apu.noise.length_counter) 
  {
    apu.noise.length_counter--;
  }
  
  update_pulse1_sweep();
  update_pulse2_sweep();
}

void update_frame_irq()
{
  if (apu.irq_inhibit_flag == 0)
  {
    apu.frame_interrupt = 1;
    apu_update_irq_flag();
  }
}

void apu_generate_sound()
{
  const uint16_t seg = apu_audio_seg;  // 用独立计数器，避免写$4017复位counter导致分段错乱

  // 每帧恰一次(帧首 seg==0)：Bresenham 分数累加决定本帧样本数 798/799 交替
  // 均值 = 798 + 685/1000 = 798.685 → 48000/798.685 ≈ 60.0988fps，对齐真机 NTSC
  // 关键约束：四次分段调用必须共享同一个 N，所以只在 seg==0 时刷新
  if (seg == 0)
  {
    apu_n_frac += SAMPLES_FRAC;          // 小数部分按千分位累加
    apu_frame_n = SAMPLES_INT + 1;       // 先按 799 记
    if (apu_n_frac >= 1000)
    {
      apu_n_frac -= 1000;                // 小数进位 → 本帧用 799
    }
    else
    {
      apu_frame_n--;                     // 未进位 → 回落 798
    }
  }

  const uint16_t sample_start = (uint16_t)(seg *  apu_frame_n / 4);
  const uint16_t sample_end = (uint16_t)((seg + 1) *  apu_frame_n / 4);

  //确定pulse1的状态
  uint8_t pulse1_active = apu.pulse1_status && apu.pulse1.length_counter > 0 && 
                          apu.pulse1.cur_period >= 8 && apu.pulse1.cur_period <= 0x7FF;
  uint8_t pulse1_volume = pulse1_active ? (apu.pulse1.C? apu.pulse1.VVVV : apu.pulse1.env_decay):0;
  const uint32_t pluse1_inc = (apu.pulse1.cur_period >= 8) ?
        (uint32_t)((uint64_t)CPU_CLOCK * 65536 / ((uint64_t)NES_APU_SAMPLE_RATE * 16 * (apu.pulse1.cur_period + 1))) : 0;
    const uint8_t* p1_duty = apu_pulse_wave[apu.pulse1.DD];

    //确定pulse2的状态
  uint8_t pulse2_active = apu.pulse2_status && apu.pulse2.length_counter > 0 && 
                          apu.pulse2.cur_period >= 8 && apu.pulse2.cur_period <= 0x7FF;
  uint8_t pulse2_volume = pulse2_active ? (apu.pulse2.C? apu.pulse2.VVVV : apu.pulse2.env_decay):0;
  const uint32_t pluse2_inc = (apu.pulse2.cur_period >= 8) ?
        (uint32_t)((uint64_t)CPU_CLOCK * 65536 / ((uint64_t)NES_APU_SAMPLE_RATE * 16 * (apu.pulse2.cur_period + 1))) : 0;
    const uint8_t* p2_duty = apu_pulse_wave[apu.pulse2.DD];


  //确定三角波的状态,三角波定时器每CPU周期计时(不除以2),32步序列: freq = fCPU/(32*(t+1))
  //period < 2 保护（apu.cpp:398）：对，真机对 t=0/1 直接跳过阶梯推进，你按 nesdev 做了
  uint8_t triangle_active = apu.triangle_status && apu.triangle.length_counter > 0 && apu.triangle.linear_counter > 0 && 
                            apu.triangle.cur_period >= 2;
  uint32_t triangle_inc = triangle_active ? (uint32_t)((uint64_t)CPU_CLOCK * 65536 / 
                          ((uint64_t)NES_APU_SAMPLE_RATE * 32 * (apu.triangle.cur_period + 1))):0;

  //确定noise的状态
  uint8_t noise_active = apu.noise_status && apu.noise.length_counter > 0;
  uint8_t noise_volum = noise_active ? (apu.noise.C ? apu.noise.VVVV : apu.noise.env_decay):0;
  uint16_t noise_period = noise_period_table[apu.noise.PPPP];
  uint32_t noise_inc = noise_active ? (uint32_t)((uint64_t)CPU_CLOCK * 65536 / ((uint64_t)NES_APU_SAMPLE_RATE * noise_period)) : 0;
  uint8_t noise_mode = apu.noise.M;

   // 缓存到局部变量加速热循环
    uint32_t p1_phase = apu.pulse1.phase_acc;
    uint32_t p2_phase = apu.pulse2.phase_acc;
    uint32_t t_phase = apu.triangle.phase_acc;

    uint32_t noise_acc = apu.noise.lfsr_acc;
    uint16_t lfsr = apu.noise.lfsr;

  for (uint16_t i = sample_start; i < sample_end; i++)
  {
    // Pulse 1: step = phase / (65536/8) = phase >> 13
        const uint8_t p1_out = p1_duty[(p1_phase >> 13) & 7] * pulse1_volume;
        p1_phase += pluse1_inc;

        // Pulse 2
        const uint8_t p2_out = p2_duty[(p2_phase >> 13) & 7] * pulse2_volume;
        p2_phase += pluse2_inc;

        // Triangle: step = phase / (65536/32) = phase >> 11
        const uint8_t triangle_out = triangle_active ? apu_triangle_wave[(t_phase >> 11) & 31] : 0;
        t_phase += triangle_inc;

        // Noise LFSR
        uint8_t noi_out = 0;
        if (noise_active) {
            noise_acc += noise_inc;
            uint32_t steps = noise_acc >> 16;
            noise_acc &= 0xFFFF;
            for (uint32_t s = 0; s < steps; s++) {
                uint16_t fb;
                if (noise_mode) {
                    fb = ((lfsr ^ (lfsr >> 6)) & 1) << 14;
                } else {
                    fb = ((lfsr ^ (lfsr >> 1)) & 1) << 14;
                }
                lfsr = (lfsr >> 1) | fb;
            }
            noi_out = (uint8_t)((lfsr & 1) * noise_volum);
        }

        // 混音: 线性近似 https://www.nesdev.org/wiki/APU_Mixer#Linear_Approximation
        // pulse_out ≈ 0.00752*(p1+p2), tnd_out ≈ 0.00851*tri + 0.00494*noise + 0.00335*dmc
        // 乘以256并使用定点 >>7: (247*(p1+p2) + 279*tri + 162*noise + 110*dmc) >> 7
       // uint16_t mixed = (uint16_t)((247 * ((uint16_t)p1_out + p2_out) + 279 * tri_out + 162 * noi_out
       //                     + 110 * dmc_out) >> 7);
       uint16_t mixed = (uint16_t)((247 * ((uint16_t)p1_out + p2_out) + 279 * triangle_out + 162 * noi_out ) >> 7);
        apu.sample_buffer[i] = (uint8_t)(mixed > 255 ? 255 : mixed);

        // DMC 定时器推进（只在本通道使能时才有开销）
        //if (apu->dmc.enabled) nes_apu_dmc_advance(nes, dmc_step_q8);
    }

    // 写回相位累加器
    apu.pulse1.phase_acc = p1_phase;
    apu.pulse2.phase_acc = p2_phase;
    apu.triangle.phase_acc = t_phase;
    apu.noise.lfsr_acc = noise_acc;
    apu.noise.lfsr = lfsr;

    // 每4段输出一次音频(每视频帧一次)
    if (seg == 3) {
        apu_i2s_output();
    }
    apu_audio_seg = (uint8_t)((seg + 1) & 3);
  
  
}

void apu_run()
{
  uint8_t beat_type = apu.counter % 4;
  if (!apu.mode)  //0=freerun,1=external synchronization mode
  {
    switch (beat_type)  //四部模式
    {
      case 0:
        update_envelope_and_linear_counter();
        break;
      case 1:
        update_length_counter_and_sweep();
        update_envelope_and_linear_counter();
        break;
      case 2:
        update_envelope_and_linear_counter();
        break;
      case 3:
        update_frame_irq();
        update_length_counter_and_sweep();
        update_envelope_and_linear_counter();
        break;
      default:
        break;
    }
  }
  else  //五步步骤暂时为实现
  {
    printf("APU use step five mode\n");
  }

  apu_generate_sound();
  apu.counter++;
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
        // 低5位是通道使能位，高3位是只读状态(open_bus/frame_irq/dmc_irq)，写入时保持不变
        apu.status = (uint8_t)((apu.status & 0xE0) | (data & 0x1F));
        // TODO: bit0-3 为 0 时清零对应通道 length counter
        // TODO: bit4 为 0 时停止 DMC
        if (apu.pulse1_status == 0)
        {
          apu.pulse1.length_counter=0;
        }
        if (apu.pulse2_status==0)
        {
          apu.pulse2.length_counter=0;
        }
        if (apu.triangle_status==0)
        {
          apu.triangle.length_counter=0;
        }
        if (apu.noise_status==0)
        {
          apu.noise.length_counter=0;
        }
        /* DMC enable: 0->1 restarts the sample when nothing is playing, 1->0 stops it
             * and clears the interrupt flag. */
        if (apu.dmc_status) {
            if (apu.dmc.bytes_remaining == 0u) {
                //nes_apu_dmc_restart(&nes->nes_apu.dmc);
            }
        } else {
            //nes_apu_dmc_stop(&nes->nes_apu.dmc);
            apu.dmc.irq_flag = 0;
        }
        apu.dmc.I = apu.dmc_status;
        apu_update_irq_flag();
        break;
      case 0x17:
        apu.frame_counter = data;
        if (apu.irq_inhibit_flag)
        {
          /* code */
          apu.frame_interrupt = 0;
          apu_update_irq_flag();
        }
        apu.counter = 0;
        // TODO: 复位 Frame Counter（节拍归零，3 周期后触发第一拍）
        //写入会复位 Frame Counter__（节拍从头开始）。现在只存值，等实现 Frame Counter 时要补上复位逻辑。
        if (apu.mode)
        {
          update_length_counter_and_sweep();
          update_envelope_and_linear_counter();
        }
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
  return status;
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