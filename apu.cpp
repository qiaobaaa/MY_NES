#include "apu.h"
#include "bus.h"
#include <string.h>
#include <stdio.h>
#include <Arduino.h>
#include <ESP_I2S.h>

// I2S 引脚与 i2s_example 保持一致（该工程已确认发声正常）
#define APU_I2S_BCLK 14
#define APU_I2S_LRC  15
#define APU_I2S_DIN  13

static uint8_t sample_buffer[SAMPLES_PER_FRAME_MAX];

static I2SClass apu_i2s;
static bool apu_i2s_ok = false;
static int16_t apu_i2s_buf[SAMPLES_PER_FRAME_MAX * 2];  // 16bit 立体声：L/R 交错，尺寸按上限 800 固定分配
static uint16_t apu_volume_q8 = 256;                    // 软件音量增益 Q8：0=静音，256=原始音量，始终为偶数
static uint32_t apu_volume_raw_q4 = 0;                  // 滤波后的 ADC 原始值，Q4 定点(raw*16)

// 读取电位器原始 ADC 值：4 次平均降低瞬时噪声。
static uint16_t apu_volume_read_raw()
{
  uint32_t sum = 0;
  for (uint8_t i = 0; i < 4; i++) {
    sum += (uint16_t)analogRead(VOLUME_CONTROL);
  }
  return (uint16_t)(sum >> 2);
}

// 把 ADC 原始值通过平方曲线换算为 Q8 音量增益(0~256)。
// 强制输出偶数：避免 16bit 输出样本最低位随音量值奇偶翻转。
static uint16_t apu_volume_raw_to_gain(uint16_t raw)
{
  if (raw > 4095u) {
    raw = 4095u;
  }
  uint32_t target = (uint32_t)(((uint64_t)raw * raw * 256ULL) /
                               (4095ULL * 4095ULL));
  if (target > 256u) {
    target = 256u;
  }
  target &= ~1u;  // 只保留偶数：0,2,4,...,256
  return (uint16_t)target;
}

static void apu_volume_init()
{
  pinMode(VOLUME_CONTROL, INPUT);
  analogReadResolution(12);
  const uint16_t raw = apu_volume_read_raw();
  apu_volume_raw_q4 = (uint32_t)raw << 4;
  apu_volume_q8 = apu_volume_raw_to_gain(raw);  // 初始化即对齐当前旋钮位置，避免开机爆音
}

static void apu_volume_update()
{
  const uint16_t raw = apu_volume_read_raw();
  const int32_t raw_target_q4 = (int32_t)raw << 4;
  const int32_t raw_diff = raw_target_q4 - (int32_t)apu_volume_raw_q4;

  // 对 ADC 原始值做一阶低通(时间常数约 8 帧/133ms)，先压掉中点位 ADC 抖动。
  apu_volume_raw_q4 = (uint32_t)((int32_t)apu_volume_raw_q4 + raw_diff / 8);
  const uint16_t raw_filtered = (uint16_t)((apu_volume_raw_q4 + 8u) >> 4);
  const uint16_t target = apu_volume_raw_to_gain(raw_filtered);

  const int32_t diff = (int32_t)target - (int32_t)apu_volume_q8;
  // 两端必须能精确落到 0 / 256，否则死区会让最小音量残留 2/256。
  if (target == 0u) {
    apu_volume_q8 = 0u;
  } else if (target == 256u) {
    apu_volume_q8 = 256u;
  } else if (diff >= 4 || diff <= -4) {
    int32_t step = diff / 4;        // 约 60ms 平滑
    step = (step / 2) * 2;          // 每次也只走偶数步，音量 q8 始终为偶数
    if (step == 0) {
      step = (diff > 0) ? 2 : -2;
    }
    apu_volume_q8 = (uint16_t)((int32_t)apu_volume_q8 + step);
    if (apu_volume_q8 > 256u) {
      apu_volume_q8 = 256u;
    }
  }
}

/*
static uint8_t apu_audio_seg = 0;                    // 音频分段计数器(0~3)，独立于 frame counter
// —— 可变帧长状态：每帧仅在帧首(seg==0)计算一次，四次分段共享同一个 N ——
static uint16_t apu_frame_n = SAMPLES_INT;           // 本帧产出样本数(798 或 799)
static uint32_t apu_n_frac  = 0;                     // 千分位小数累加器(Bresenham，与 113/113/114 同款)
*/

uint8_t apu_audio_seg = 0;                    // 音频分段计数器(0~3)，独立于 frame counter
// —— 可变帧长状态：每帧仅在帧首(seg==0)计算一次，四次分段共享同一个 N ——
uint16_t apu_frame_n = SAMPLES_INT;           // 本帧产出样本数(798 或 799)
uint32_t apu_n_frac  = 0;    

// ===================== DMC 定时器步长：全工程唯一的时间换算率 =====================
// 语义：1 个输出采样 = 多少个 CPU 周期（Q16 定点）= CPU_CLOCK / NES_APU_SAMPLE_RATE
// 与 pulse/pulse2/triangle/noise 的 inc 完全同源(都只含 CPU_CLOCK 与 NES_APU_SAMPLE_RATE)，
// 于是五个通道的频率基准唯一，不可能互相失谐。
//
// 旧写法的问题(已原样注释保留在 apu_generate_sound() 里)：
//   dmc_seg_cycles = CPU_CLOCK / (4*APU_FRAME_RATE) = 7457  ← 隐含"一帧 = 1/60.000s"
//   而帧样本数 apu_frame_n = 798.685                        ← 隐含"一帧 = 1/60.0988s"(真机值)
//   两者相差 0.16%，等于 DMC 比自家另外四个通道高 2.8 音分；
//   绝对偏差相对真机不可听，通道间失谐会产生随音高线性放大的拍频(f×0.0016)。
//
// 精度：真值 = 1789773*65536/48000 = 2443636.736 → 就近取整 2443637，残差 +0.108ppm(+0.00019 音分)，
//       已在晶振容差(20~50ppm)之下约 200 倍，是物理地板。
// 注意"步长恒定 ≠ 输出节奏恒定"：timer_acc 的余数不清零，tick 间隔自动呈 9,9,8,9,8… 交替，
//       period=320 时均值恰为 8.58260 采样 = 178.79us = 320 个 CPU 周期。与 113/113/114、798/799 同母题。
// 溢出核对：最大 period = 428<<16 = 28053504，timer_acc 峰值 < 28053504+2443637 = 30497141 << 2^32(余量 140 倍)
#define DMC_TIMER_SHIFT 16
#define DMC_STEP_Q16    ((uint32_t)((((uint64_t)CPU_CLOCK << DMC_TIMER_SHIFT) + (NES_APU_SAMPLE_RATE / 2u)) / NES_APU_SAMPLE_RATE))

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

static const uint16_t dmc_rate_table[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54
};

void apu_init()
{
  memset(&apu, 0, sizeof(apu));
  apu_audio_seg = 0;
  apu_frame_n   = SAMPLES_INT;  // 可变帧长累加器一并复位，避免切换游戏残留相位残差
  apu_n_frac    = 0;

  apu.status = 0;
  apu.noise.lfsr = 1;

  apu.dmc.silence = 1;
  apu.dmc.timer_period = dmc_rate_table[0];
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
  apu_volume_init();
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
  apu_volume_update();
  const uint16_t volume_q8 = apu_volume_q8;
  // sample_buffer 是 NES 混音后的无符号 8bit 值（两路方波最大约 58）
  // 左移 8 位得到 16bit 量程，再乘电位器 Q8 音量增益并限幅
  // 循环上界用本帧实际样本数 apu_frame_n(798/799)，不再用固定宏
  for (uint16_t i = 0; i < apu_frame_n; i++)
  {
    //int32_t s = (int32_t)apu.sample_buffer[i] << 8;
    int32_t s = (int32_t)sample_buffer[i] << 8;
    s = (s * (int32_t)volume_q8) >> 8;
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
  apu.irq_flag = (apu.frame_interrupt || apu.dmc.irq_flag) ? 1u :0u;
}

static inline void dmc_restart()
{
  //DPCM samples must begin in the memory range $C000–$FFFF at an address set by register $4012 (address = ).$C000 + (A * 64)
  apu.dmc.cur_address = (uint16_t)(0xC000 + ((uint16_t)apu.dmc.sample_addr << 6));
  //The length of the sample in bytes is set by register $4013 (length = ).(L * 16) + 1 bytes,<<4就像等于*16
  apu.dmc.bytes_remaining = (uint16_t)(((uint16_t)apu.dmc.sample_len << 4) + 1u);
  apu.dmc.silence = 0;
  apu.dmc.bits_remaining = 0;
}

static inline void dmc_stop()
{
  apu.dmc.silence = 1; //静音
  apu.dmc.bytes_remaining = 0;
  apu.dmc.bits_remaining = 0;
}

static void dmc_tick()
{
    if (!apu.dmc.enable) return;

    if (!apu.dmc.silence) {
        if (apu.dmc.bits_remaining == 0u) {
            apu.dmc.shift_reg = apu.dmc.cur_sample;
            //重新重置为从8开始计时
            apu.dmc.bits_remaining = 8u;
        }
        if (apu.dmc.shift_reg & 1u) {
            if (apu.dmc.dmc_out <= 125u) apu.dmc.dmc_out = (uint8_t)(apu.dmc.dmc_out + 2u);
        } else {
            if (apu.dmc.dmc_out >= 2u)   apu.dmc.dmc_out = (uint8_t)(apu.dmc.dmc_out - 2u);
        }
        apu.dmc.shift_reg >>= 1;
        apu.dmc.bits_remaining--;
    }

    /* Refill the sample buffer when it has been shifted out. */
    if (apu.dmc.bits_remaining == 0u && apu.dmc.bytes_remaining > 0u) {
        apu.dmc.cur_sample = apu_dmc_read(apu.dmc.cur_address);
        apu.dmc.cur_address = (apu.dmc.cur_address == 0xFFFFu) ? 0x8000u : (uint16_t)(apu.dmc.cur_address + 1u);
        apu.dmc.bytes_remaining--;
        if (apu.dmc.bytes_remaining == 0u) {
            if (apu.dmc.L) {
              dmc_restart();
            } else {
                apu.dmc.silence = 1;
                if (apu.dmc.I) {
                    apu.dmc.irq_flag = 1;
                    apu_update_irq_flag();
                }
            }
        }
    }
}

static void dmc_advance(uint32_t dmc_step)
{
  // 阈值与步长统一用 Q16(原来 Q8)：截断残差从 0.0153% 降到 0.108ppm
  // uint32_t period = (uint32_t)apu.dmc.timer_period << 8;
  // if (period == 0u) period = 256u;
  uint32_t period = (uint32_t)apu.dmc.timer_period << DMC_TIMER_SHIFT;
  if (period == 0u) period = (1u << DMC_TIMER_SHIFT);
    apu.dmc.timer_acc += dmc_step;
    while (apu.dmc.timer_acc >= period) {
        apu.dmc.timer_acc -= period;
        dmc_tick();
        if (!apu.dmc.enable) { apu.dmc.timer_acc = 0; break; }
    }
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


    // DMC: 每个输出采样把定时器推进"每采样对应的 CPU 周期"（Q16 定点），
    // 这样 DAC 电平的变化跟得上采样率，而不是每 1/4 帧才跳一次。
    //把cpu的时钟周期对应到采样点上面，使两个线统一
    // —— 旧：按"段"折算周期预算，锚点是 CPU_CLOCK/240(隐含 60.000Hz)，与帧样本数的 60.0988Hz 不同源，
    //          导致 DMC 相对 pulse/tri/noise 高 0.16%；且每段一次 64 位除法、步长在 9544/9592 间抖动。
    // uint32_t dmc_seg_samples = (uint32_t)(sample_end - sample_start);
    // uint32_t dmc_seg_cycles = (uint32_t)(CPU_CLOCK / ((uint32_t)4u * APU_FRAME_RATE));
    // uint32_t dmc_step = (dmc_seg_samples != 0) ? (uint32_t)(((uint64_t)dmc_seg_cycles << 8) / dmc_seg_samples) : 0u;
    // —— 新：锚点改为唯一汇率 CPU_CLOCK/NES_APU_SAMPLE_RATE(见文件头 DMC_STEP_Q16)，
    //          编译期常量、热循环零除法、与其余四通道严格同调。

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
       uint16_t mixed = (uint16_t)((247 * ((uint16_t)p1_out + p2_out) + 279 * triangle_out + 162 * noi_out  + 
                        110* apu.dmc.dmc_out) >> 7);
        //apu.sample_buffer[i] = (uint8_t)(mixed > 255 ? 255 : mixed);
        sample_buffer[i] = (uint8_t)(mixed > 255 ? 255 : mixed);

        // DMC 定时器推进（只在本通道使能时才有开销）
        //if (apu.dmc.enable) dmc_advance(dmc_step);
        if (apu.dmc.enable) dmc_advance(DMC_STEP_Q16);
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

/* APU 帧序列器(Frame Counter / frame sequencer)
 *
 * 硬件节拍(来自 nesdev APU Frame Counter 页，APU cycles 为 NTSC)：
 *
 *   4 拍模式 ($4017.7 = M = 0，freerun)          周期 29830 CPU cycles = 16.667ms(60.000Hz)
 *     step  APU周期   Envelope/线性计数器   Length/Sweep   IRQ
 *       1      3728        Clock               -           -
 *       2      7456        Clock               -           -
 *       3     11185        Clock             Clock         -
 *       4     14914        Clock             Clock      置位(若 I=0)
 *     → Envelope 240Hz / Length 120Hz / IRQ 60Hz
 *
 *   5 拍模式 ($4017.7 = M = 1，external synchronization)  周期 37281 CPU cycles = 20.83ms(48Hz)
 *     step  APU周期   Envelope/线性计数器   Length/Sweep   IRQ
 *       1      3728        Clock               -           -
 *       2      7456        Clock             Clock         -
 *       3     11185        Clock               -           -
 *       4     14914          -                  -          -     ← 空拍，硬件就是这样
 *       5     18642        Clock             Clock         -
 *     → Envelope 192Hz(不均匀) / Length 96Hz(不均匀) / **永不产生 IRQ**
 *
 * 下面用 counter%4 / counter%5 建模，counter 从 0 开始，故 counter 值 = 硬件 step - 1。
 *
 * 调用频率：本函数每视频帧被调 4 次(主循环帧首 1 次 + 扫描线 65/131/197 各 1 次)，
 * 即节拍周期 = 1/4 视频帧 = 4.160ms = 7445 CPU cycles，比硬件的 7457.5 快 0.166%。
 * 这个 0.166% 正是 wiki 那个老数字(29830 vs 29780.5)的同一件事，只是方向相反：
 * 真机是"帧计数器落后于视频帧"，这里是"帧计数器被锁死在视频帧上"。
 * 包络是振幅台阶、长度计数器是几十秒量级的倒计时，0.166% 听不出来，故不修。
 */
void apu_run()
{
  uint8_t beat_type = 0;
  if (!apu.mode)  //0=freerun,1=external synchronization mode
  {
    beat_type = apu.counter % 4;
    switch (beat_type)  //四拍模式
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
  else  //M=1：五拍模式(外部同步)。用于让软件在 VBlank 里写 $4017 把序列对齐到视频帧
  {
    beat_type = apu.counter % 5;
    switch (beat_type)  //五拍模式：0,1,2,3,4 对应硬件 step 1..5
    {
      case 0:  //step 1: 只时钟包络与三角波线性计数器
        update_envelope_and_linear_counter();
        break;
      case 1:  //step 2: 包络 + 长度计数器/扫频(半帧拍)
        update_length_counter_and_sweep();
        update_envelope_and_linear_counter();
        break;
      case 2:  //step 3: 只时钟包络
        update_envelope_and_linear_counter();
        break;
      case 3:  //step 4: 硬件在这一拍什么都不做，必须留空——
               //若在这里也时钟包络，Envelope 会从 192Hz 变成 240Hz、Length 从 96Hz 变成 120Hz，
               //五拍模式就退化成了四拍模式(只是 IRQ 被关掉)。
        break;
      case 4:  //step 5: 包络 + 长度计数器/扫频
        update_length_counter_and_sweep();
        update_envelope_and_linear_counter();
        break;
      default:
        break;
    }
    //注意：五拍模式下 update_frame_irq() 一次都不能调(wiki: "the interrupt flag is NEVER set")。
    //但已经挂起的 frame_interrupt 不会在这里自动清——硬件也只能靠"读 $4015"或
    //"写 $4017 且 I=1"清除，所以本分支不清是对的。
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
        apu.dmc.timer_period = dmc_rate_table[apu.dmc.RRRR];
        if (apu.dmc.I) {
          /* Writing $4010 with the IRQ enable bit set clears the DMC interrupt flag. */
          apu.dmc.irq_flag = 0;
          apu_update_irq_flag();
        }
        break;
      case 0x11:
        apu.dmc.load_counter = data;
        apu.dmc.dmc_out = apu.dmc.load_counter;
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
        /* 硬件规定：写 $4015 的"任意值"都会清 DMC 的 IRQ pending 标志
         * (APU DMC 页："cleared by writing any value to $4015 or by clearing the I bit in $4010")。
         * 原来只在 bit4=0 的分支清，游戏用"写 $4015 且 bit4=1"来 ack DMC 中断时标志不落，
         * IRQ 线一直拉着 → IRQ 风暴。所以清标志必须无条件，放在 if/else 之前。 */
        apu.dmc.irq_flag = 0;
        /* DMC enable: 0->1 restarts the sample when nothing is playing, 1->0 stops it. */
        if (apu.dmc_status) {
          if (apu.dmc.bytes_remaining == 0u) {
            dmc_restart();
          }
        } else {
          dmc_stop();
        }
        apu.dmc.enable = apu.dmc_status;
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
        //写 $4017 会把序列器节拍归零，下一拍从 step 1(只时钟包络)重新开始
        apu.counter = 0;
        /* 若写入的 M 位(bit7)=1，硬件在复位节拍的"同时"立刻产生一次 Quarter frame 与
         * Half frame 时钟(即包络 + 长度计数器/扫频各走一格)。这正是"外部同步"的用意：
         * 游戏在 VBlank 开头写 $4017|$80，就能把序列器的相位钉在视频帧上，
         * 而且从这一刻起还有约 7454 CPU cycles 的空隙可用来做别的初始化。 */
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
  //apu.dmc.irq_flag = 0;           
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