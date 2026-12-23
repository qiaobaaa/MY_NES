# ESP32-P4 NES 模拟器 APU / I2S 音频输出原理解析

> 适用代码：`NESv0_16_novtable_apu`  
> 当前参数：`NES_APU_SAMPLE_RATE = 48000`，`SAMPLES_PER_FRAME = 800`，16bit 立体声，I2S 引脚 BCLK=14 / LRC=15 / DIN=13

---

## 1. 为什么是 6 × 240 = 1440 帧？

这个数字来自 Arduino-ESP32 的 `ESP_I2S` 库默认 DMA 配置，位置：

`C:\Users\86183\AppData\Local\Arduino15\packages\esp32\hardware\esp32\3.3.10-cn\libraries\ESP_I2S\src\ESP_I2S.cpp`

```cpp
#define I2S_DEFAULT_CFG(_port) \
  { \
    .id = (i2s_chan_id_t)_port, .role = I2S_ROLE_MASTER, \
    .dma_desc_num = 6, .dma_frame_num = 240, \
    .auto_clear = true, ... \
  }
```

- `dma_desc_num = 6`：DMA 链表有 **6 个描述符**
- `dma_frame_num = 240`：每个描述符能装 **240 个音频帧**
- 这里的“1 帧音频”指一组 **L + R 立体声采样**；16bit 立体声下占 `2 × 2 = 4 字节`
- 总环形容量：

```
6 × 240 = 1440 个音频帧
1440 帧 × 4 字节 = 5760 字节
1440 / 48000 = 0.030 s = 30 ms
```

也就是说，I2S 硬件 DMA 里最多屯着约 **30ms 的待播放音频**。  
`ESP_I2S` 的 `I2SClass` 没有暴露修改 DMA 描述符数量的接口；如果要改，需要绕过 `I2SClass`，直接用 ESP-IDF 的 `i2s_new_channel()` 配置。

另外 `auto_clear = true` 表示：当 DMA 队列被抽空、没有新数据时，硬件会自动往缓冲填 0，表现为静音；如果队列时而有数据、时而抽空，就会变成断续/爆音。

---

## 2. 当前代码的数据流与阻塞点

### 2.1 每视频帧调用 `apu_run()` 4 次

`NESv0_16_novtable_apu.ino`：

- 第 381 行：帧开始时调用一次 `apu_run()`
- 第 491 / 493 行：扫描线 `scanline % 66 == 65` 时调用，`scanline < 240` 范围内命中 **65、131、197** 共 3 次

所以一帧正好调用 4 次 `apu_run()`，对应音频缓冲的 4 段（`apu_audio_seg` 0→1→2→3）。

### 2.2 每段生成 200 帧，第 4 段统一写 I2S

`apu.cpp`：

- 第 334-336 行：用 `apu_audio_seg` 计算本段样本范围，每段 `800 / 4 = 200` 帧
- 第 385-388 行：`seg == 3` 时调用 `apu_i2s_output()`，然后推进分段
- 第 52-77 行：`apu_i2s_output()`
  - 把 `sample_buffer[800]`（8bit 无符号）转成 `int16_t` 立体声（左右声道同值），写入 `apu_i2s_buf[1600]`
  - 第 69 行：`apu_i2s.write((const uint8_t *)apu_i2s_buf, sizeof(apu_i2s_buf));`

### 2.3 真正的阻塞点

调用链：

```
emu_run_frame() 扫描线循环
  → scanline == 197 时 apu_run()
    → apu_generate_sound() 的 seg == 3 分支（apu.cpp:385）
      → apu_i2s_output()（apu.cpp:52）
        → apu_i2s.write(...)（apu.cpp:69）        ← 阻塞点
          → I2SClass::write()
            → i2s_channel_write(tx_chan, ..., _timeout)
              → DMA 6 个描述符全满，等待硬件发完腾出空间
```

阻塞时间发生在 **`apu.cpp:69` 的 `i2s.write()`**，而且是在 **scanline 197 的渲染循环中间**等待。

### 2.4 阻塞时 CPU 在做什么？

- 阻塞期间任务进入阻塞等待（不空耗 CPU）
- I2S 外设作为 Master 自己产生 BCLK/WS 时钟，DMA 后台按 48kHz 持续发送
- `i2s.write()` 负责把 3200 字节（800 帧）拷贝进 DMA 描述符；拷贝本身只有微秒级，主要耗时是等描述符空位

---

## 3. I2S 的“消化能力”

当前配置：

```
采样率 Fs = 48000 帧/秒（每帧含 L/R 两个 16bit 采样）
每视频帧写入 N = 800 帧
每帧字节数 = 800 × 2 × 2 = 3200 字节
每秒字节数 = 48000 × 4 = 192000 字节/秒
```

I2S 硬件按 48kHz 消耗，所以每秒只能消化 **48000 个音频帧**：

```
最多支持的游戏帧率 = Fs / N = 48000 / 800 = 60 fps
每游戏帧至少占用时间 = N / Fs = 800 / 48000 = 16.667 ms
```

稳态下 DMA 环形缓冲基本是满的（约 1440 帧 = 30ms）。CPU 计算一帧耗时 `T_c` 毫秒，这段时间 DMA 会按 `48 帧/ms` 消耗，腾出 `48 × T_c` 帧空间。写入 800 帧还需要等待：

```
阻塞时间 ≈ max(0, (800 - 48 × T_c) / 48)
         = max(0, 16.667 - T_c) ms
一帧实际总耗时 ≈ max(T_c, 16.667) ms
```

| CPU+PPU 一帧耗时 T_c | 计算期间 DMA 腾出空间 | `i2s.write()` 阻塞 | 一帧实际总耗时 | 说明 |
|---|---|---|---|---|
| 0 ms | 0 帧 | ≈ 16.7 ms | ≈ 16.7 ms | 完全被音频锁住 |
| 5 ms | 240 帧 | ≈ 11.7 ms | ≈ 16.7 ms | 余量被阻塞吃掉 |
| 10 ms | 480 帧 | ≈ 6.7 ms | ≈ 16.7 ms | |
| 11.1 ms（90fps） | ≈ 533 帧 | ≈ 5.6 ms | ≈ 16.7 ms | 这是当前优化后的典型情况 |
| 15 ms | 720 帧 | ≈ 1.7 ms | ≈ 16.7 ms | 仍在安全区，仍稳定 60fps |
| 16.67 ms | 800 帧 | ≈ 0 ms | ≈ 16.7 ms | 临界点 |
| 20 ms | 960 帧 | 0 ms | 20 ms | 单帧微卡顿；30ms 的 DMA 缓冲还能吸收，不立刻爆音 |
| 持续 > 16.67 ms | 每次都够 | 0 ms | 按 T_c | 平均帧率低于 60fps，DMA 最终被抽空 → 欠载/爆音 |
| 单帧 > 约 30 ms | 超过 1440 帧 | 0 ms | >30 ms | DMA 直接抽空，auto_clear 补零 → 断音/爆音 |

补充：

- 启动最初 1~2 帧 DMA 队列是空的，`write()` 几乎不阻塞；队列填满后才进入上面的稳态
- 稳态下即使 CPU 耗时逐帧抖动（如 5~15ms 间变化），阻塞时间会反向调整，总帧间隔仍被压在 16.67ms 左右
- 只有 CPU 耗时超过 16.67ms 时才会真正掉出 60fps；偶发超过但不到 30ms 时，DMA 里已有存量可以顶住声音，但那一帧画面本身会变长（微卡顿）
- `write()` 的默认超时来自 Arduino `Stream::_timeout`（ESP_I2S 继承 Stream），通常为 1000ms；正常 60fps 下不会触发超时

---

## 4. 改变采样率 / 每帧样本数的关系

核心公式只有一个：

```
每游戏帧的音频时长 = N / Fs
帧率上限 = Fs / N
```

其中 `N = SAMPLES_PER_FRAME`（`apu.h:5`），`Fs = NES_APU_SAMPLE_RATE`（`apu.h:7`）。  
注意：`N` 的单位是“立体声音频帧”（L+R 一对），当前 `apu_i2s_buf` 长度是 `N × 2` 个 int16。

### 4.1 NES 原生帧率

- NTSC 制式：**60.0988 fps**（由 PPU 341×262 扫描时序和约 5.369MHz 点时钟决定）
- PAL 制式：50 fps

当前 `48000 / 800 = 60.0 fps`，比 NTSC 真机慢约 **0.16%**（可忽略）。  
若要严格对齐，可取：

- `Fs = 48079`，`N = 800` → `60.09875 fps`；或
- `Fs = 48000`，每帧 `≈798.67` 个样本（需要小数累加，或者长期平均处理）

### 4.2 常见组合对照

| Fs | N（每帧样本） | N / Fs | 帧率上限 | 结果 |
|---|---|---|---|---|
| 48000 | 800 | 16.67 ms | 60 fps | 当前配置，正常音质、音画同步 |
| 48000 | 400 | 8.33 ms | 120 fps（理论上） | 音频每帧只覆盖 8.33ms，相对 1/60s 游戏帧时长被压缩，声音/音符时值不再同步；实际还会受 CPU 限制 |
| 48000 | 80 | 1.67 ms | 600 fps（理论上） | I2S 不再限制帧率，实际回到 CPU/PPU 限制（约 90fps）；每帧声音 1.67ms 后 DMA 抽空补零，声音严重断续 |
| 4800 | 80 | 16.67 ms | 60 fps | 帧率仍是 60fps，但音频质量降到 4.8kHz（奈奎斯特 2.4kHz），很闷 |
| 8000 | 80 | 10.00 ms | 100 fps（理论上） | 实际受 CPU 约 90fps 限制；每帧音频比帧间隔短约 1ms，约 10% 时间欠载静音，音质也差 |
| 8000 | 133 | 16.63 ms | ≈60 fps | 帧率仍锁在 60fps，只是 8kHz 低音质 |
| 48000 | 799 | 16.65 ms | 60.075 fps | 接近 NTSC 真机 |
| 96000 | 1600 | 16.67 ms | 60 fps | 音质更好，帧率不变，但 APU 混音计算量翻倍 |

### 4.3 关键结论

1. **只降采样率、不改 N**：音频播放时间变长 → 帧率被拖慢，音调变低/变慢（例如 48000→8000 而 N 仍为 800，一帧要 100ms → 10fps）
2. **只改 N、不改采样率**：N 变小 → 每帧音频时长短于 16.67ms → I2S 不再限制帧率，回到 CPU/PPU 上限（约 90fps），但每帧音频播完后 DMA 就被抽空，出现大量静音缝隙/断音
3. **Fs 和 N 同比例缩小**（如 4800/80）：`N / Fs` 不变 → 帧率仍 60fps，只是音质变差、混音计算量变小
4. **想要帧率正确（约 60.0988fps）且声音连续、音调正确**：必须保持 `N / Fs ≈ 1 / 60.0988`，没有捷径
5. **想让帧率高于 60fps**：必须接受音频欠载、静音、快进/变调/时值压缩等取舍，或者直接不写 I2S（纯性能测试）

### 4.4 为什么 CPU 跑得越快，帧率仍锁在 16.67ms？（突发写入与蓄水池模型）

先明确单位：I2S 的 48kHz 是**每个声道每秒 48000 个采样点**，立体声下即每秒 48000 个“音频帧”（每帧 L+R 两个点）。

- 视频帧周期 1/60s = 16.67ms
- 这 16.67ms 内 I2S 消耗的音频帧数 = `48000 × 0.016667 = 800 帧`
- 所以 60fps 时，“每视频帧产出 800 帧”和“每 16.67ms 消耗 800 帧”**总量上是恰好匹配的**

那为什么实际还会阻塞？原因有两个：

1. **写入是每帧末尾的一次突发，不是均匀摊到 16.67ms 里**
   - 代码在 scanline 197 处（`apu.cpp:385-386`）一次性写 800 帧
   - `i2s.write()` 要求 DMA 环形缓冲里有连续 800 帧的空位才会立即返回；空位不够时，只能等硬件按 48 帧/ms 播完旧数据腾位置

2. **CPU+PPU 太快（90fps），环形队列会被逐渐灌满**
   - 一帧 CPU 只要 11.1ms，若不管它，产出速度 = `800 / 11.1ms ≈ 72000 帧/秒`
   - I2S 消耗只有 48000 帧/秒，生产比消费快 50%，队列以约 24000 帧/秒的速度堆积
   - 队列容量 1440 帧，大约几十毫秒（几帧）就会从空/浅涨到接近满
   - 队列满后，每帧写入 800 帧就必须等“这 16.67ms 内 DMA 还没消耗掉的那部分”腾出来：

```text
阻塞时间 ≈ 16.67ms - CPU+PPU 耗时
一帧总耗时 ≈ CPU+PPU 耗时 + 阻塞时间 = 16.67ms
```

| CPU+PPU 一帧耗时 | 计算期间 DMA 消耗 | `i2s.write()` 阻塞 | 一帧总耗时 |
|---|---|---|---|
| 5 ms | 240 帧 | ≈ 11.67 ms | ≈ 16.67 ms |
| 10 ms | 480 帧 | ≈ 6.67 ms | ≈ 16.67 ms |
| 11.1 ms（90fps） | ≈ 533 帧 | ≈ 5.56 ms | ≈ 16.67 ms |
| 15 ms | 720 帧 | ≈ 1.67 ms | ≈ 16.67 ms |
| 16.67 ms | 800 帧 | ≈ 0 ms | ≈ 16.67 ms |
| 20 ms | 960 帧 | 0 ms（但 DMA 会被慢慢抽干） | 20 ms，最终欠载爆音 |

补充说明：

- **如果 CPU 恰好是 16.67ms 一帧**：写完 800 帧后，CPU 计算的 16.67ms 里 DMA 恰好消耗 800 帧，队列回到空/浅状态，下次 `write()` 几乎不阻塞。所以阻塞并非因为“800 = 800”，而是因为 **CPU 比 60fps 快**，多出来的产量必须靠阻塞还回去。
- **环形缓冲只是“蓄水池”**：它只能吸收产量波动和提供延迟，不能提高整条链路的速度上限；上游产得越快，水越快蓄满，蓄满后上游只能跟着下游 48kHz 的出水速度走。
- 前提是 **CPU 单帧耗时不能超过 16.67ms**：一旦持续超过，蓄水池会被抽干，帧率就降为 CPU 实际耗时并伴随音频欠载爆音；只有 CPU 较快（≤16.67ms）时，才会被 I2S 精准锁在 16.67ms。

---

## 5. 把 I2S 放到另一个核能解决什么？

平均帧率上限仍然是 `Fs / N ≈ 60fps`，因为 I2S 硬件的实时消耗速率不会因为换核而变快。  
但“APU/I2S 放另一个核 + 自定义 RingBuffer/音频任务”可以：

- 把 `i2s.write()` 的阻塞等待从渲染主循环（当前在 scanline 197 中间）挪到独立的低优先级音频任务里
- 让主循环只花几十微秒把数据拷进 RingBuffer，不再被阻塞，帧提交节奏更平滑
- 用 RingBuffer 充当抖动缓冲：当某几帧 CPU 耗时突然升高（例如 20ms）时，用之前攒下的余量顶住，避免音频欠载；代价是音频延迟增加、内存占用增加
- 需要额外处理：
  - 平均速度仍会受音频时钟约束，主循环最终会在 RingBuffer 满时被反压
  - 如果不希望被反压，就要做丢旧数据/丢帧策略，并接受音频不连续
  - 若不追求正常音画同步而只想跑高帧率，最好提供“静音模式”/“快进模式”开关

---

## 6. 已修改文件、备份与精确行号汇总

### 6.1 备份文件（均在项目目录下）

| 原文件 | 备份文件 |
|---|---|
| `apu.h` | `apu.h.bak_20261216` |
| `apu.cpp` | `apu.cpp.bak_20261216` |
| `io.cpp` | `io.cpp.bak_20261216` |
| `NESv0_16_novtable_apu.ino` | `NESv0_16_novtable_apu.ino.bak_20261216` |

### 6.2 `apu.h` 修改明细

| 行号 | 修改内容 |
|---|---|
| 5 | `#define SAMPLES_PER_FRAME 800`（原 735；48000Hz / 60fps，且可被 4 整除） |
| 7 | `#define NES_APU_SAMPLE_RATE 48000`（原 44100；与验证过的 i2s_example 保持一致） |
| 176 | 新增声明 `void apu_audio_init();` |

### 6.3 `apu.cpp` 修改明细

| 行号 | 修改内容 |
|---|---|
| 2 | 新增 `#include <string.h>`（用于 `memset`） |
| 3 | 新增 `#include <stdio.h>`（用于 `printf`） |
| 4 | 新增 `#include <ESP_I2S.h>` |
| 6-9 | 新增 I2S 引脚宏：`APU_I2S_BCLK=14`、`APU_I2S_LRC=15`、`APU_I2S_DIN=13`（与 i2s_example 一致） |
| 11-14 | 新增 `static I2SClass apu_i2s`、`apu_i2s_ok`、`apu_i2s_buf[SAMPLES_PER_FRAME*2]`、`apu_audio_seg` 音频分段计数器 |
| 32-36 | `apu_init()` 改为 `memset(&apu, 0, sizeof(apu))` 并重置 `apu_audio_seg=0`，避免切换游戏残留状态 |
| 38-49 | 新增 `apu_audio_init()`：`setPins(14,15,13)` + `begin(I2S_MODE_STD, 48000, 16BIT, STEREO)`，串口打印初始化结果 |
| 52-77 | 新增 `apu_i2s_output()`：`sample_buffer[800]` 转 16bit 立体声（左右同值，样本左移 10 位并限幅），一次写 3200 字节 |
| 69 | **阻塞点**：`apu_i2s.write(...)` 写入 DMA 描述符队列，满时等待硬件腾位置 |
| 334-336 | `seg` 改为读取独立的 `apu_audio_seg`，避免游戏写 `$4017` 复位 `apu.counter` 引起分段错乱/漏输出 |
| 373 | 混音补回 `>> 7`：`(247 * (p1_out + p2_out)) >> 7`，修复溢出截断（原公式缺少右移，直接顶到 255） |
| 385-388 | `if (seg == 3) { apu_i2s_output(); }`，随后 `apu_audio_seg = (seg + 1) & 3;`，每 4 段输出一帧音频 |
| 524 | `$4015` 写分支补上 `apu.status = (apu.status & 0xE0) | (data & 0x1F);`，修复通道使能位永远为 0 导致完全静音的问题 |
| 640 | `apu_read_status()` 补上 `return status;` |

### 6.4 `io.cpp` 修改明细

| 行号 | 修改内容 |
|---|---|
| 2 | 新增 `#include "apu.h"` |
| 10-12 | `io_read()` 增加 `$4015` 读转发到 `apu_read_status()` |
| 44-48 | `io_write()` 增加 APU 寄存器写转发：`$4000-$4013`、`$4015`、`$4017` → `apu_register_write()`（`$4014` 在 bus 中已走 OAM DMA，`$4016` 仍走手柄） |

### 6.5 `NESv0_16_novtable_apu.ino` 修改明细

| 行号 | 修改内容 |
|---|---|
| 292 | `initEmulator()` 中调用 `apu_init();`（放在 `cpu_init()` 之前，使 `cpu_init` 对 `$4000-$4017` 的清零写入也被正确接收） |
| 381、491-493 | 原有每帧 4 次 `apu_run()` 调用：帧首 1 次（381 行）+ scanline 65/131/197 共 3 次（491/493 行附近），无需修改，仅记录 |
| 690 | `setup()` 中 `Serial.begin(115200);` 之后调用 `apu_audio_init();` |

### 6.6 关键参数速查

| 项目 | 当前值 | 位置 |
|---|---|---|
| 采样率 `NES_APU_SAMPLE_RATE` | 48000 | `apu.h:7` |
| 每视频帧音频帧数 `SAMPLES_PER_FRAME` | 800 | `apu.h:5` |
| 每帧音频字节数 | 800 × 2ch × 2B = 3200 字节 | `apu.cpp:13` / `apu.cpp:69` |
| 每帧音频时长 | 800 / 48000 = 16.667ms | 公式 |
| I2S DMA 总容量 | 6 × 240 = 1440 帧 = 30ms | `ESP_I2S.cpp:33/39`（库默认配置） |
| I2S 引脚 | BCLK=14、LRC=15、DIN=13 | `apu.cpp:6-9` |

---

## 7. 一句话总结

> 当前 `48000Hz / 每帧 800 样本` 让每帧音频正好占用 16.67ms，而 I2S DMA 只能按 48kHz 实时消耗；稳态下 `i2s.write()` 在 `apu.cpp:69` 等待 DMA 腾出位置，把模拟器整体锁在约 60fps。  
> 只要保持 `每帧样本数 ÷ 采样率 ≈ 1/60.0988`，无论怎么缩放这两个值，帧率上限都是约 60fps，只是音质和 APU 计算量变化；改变比例才会改变帧率，但会以声音欠载、快进/变慢、音画不同步为代价。

---

## 8. 当前工程待修问题与修改清单

> 适用工程：`NESv0_16_novtable_apu_1_fix_i2s`  
> 记录时间：2026-12-17  
> 说明：下面行号以当前文件为准，后续修改后可能会偏移；这里只列问题和修改方向，不改代码。

### 8.1 P0：需要优先处理

#### 1. `$4017` 五步模式尚未实现，且 `else` 里有热路径打印

- 位置：`apu.cpp:499-532`，重点 `apu.cpp:501`、`apu.cpp:525-528`
- 现状：
  - `beat_type = apu.counter % 4;` 固定按四步模式分拍；
  - `else` 分支只打印 `printf("APU use step five mode\n");`，没有推进包络、线性计数器和长度计数器。
- 影响：
  - 写 `$4017` bit7=1（如 `$C0`）的游戏，包络/长度计数器不推进，音乐和音效会黏连、不衰减或异常；
  - 打印在每次 `apu_run()` 都执行，使用五步模式的游戏会被串口输出严重拖慢。
- 修改方向：
  - 根据 `apu.mode` 选择拍数：四步用 `counter % 4`，五步用 `counter % 5`；
  - 五步模式下每一拍都执行 quarter frame（更新包络/三角波线性计数器）；
  - 只有第 3 拍（`counter % 5 == 2`）额外执行 half frame（长度计数器 + pulse sweep）；
  - 五步模式不产生 frame IRQ；
  - 删除 `apu.cpp:527` 的打印。
- 相关位置：
  - `$4017` 写入处理：`apu.cpp:662-678`
  - 写入 bit7=1 时立即执行 half + quarter：`apu.cpp:673-677`（现有逻辑可以保留，注意与 `counter % 5` 的配合）
  - bit6=1 清 `frame_interrupt`：`apu.cpp:664-668`（已实现）

#### 2. ROM 加载失败路径存在 double free / 失败后仍进入游戏

- 位置：`NESv0_16_novtable_apu_1_fix_i2s.ino:142-277`，`freeGameMemory()` 在 `.ino:279-309`
- 具体问题：
  1. `readRomFull()` 重试时 `f.seek(done)` 没有加文件起始偏移（`.ino:155`）。
     - `readRomFull()` 被调用时，文件已读过 16 字节 iNES header；PRG 起点是 16，CHR 起点是 `16 + prg_rom_size`。
     - 重试 seek 到 `done` 会回到文件开头，导致后续数据错位。
     - 建议进入函数时记录 `size_t base = f.position();`，重试时 `f.seek(base + done)`。
  2. `if (!romFile)` 分支只打印，没有 `return`（`.ino:170-172`）。
     - 会继续执行 `romFile.close()` 和 `initEmulator()`，用空/旧 cart 数据进入游戏。
     - 建议打印实际 `filePath` 后直接 `return`，保持文件列表状态。
  3. PRG 读取失败释放后没有置空（`.ino:215-221`，尤其 `:217`）：
     - 下次加载调用 `freeGameMemory()` 会再次 `heap_caps_free(cart.prg_rom)`，double free。
     - 修复：释放后 `cart.prg_rom = nullptr;`。
  4. CHR 读取失败释放后没有置空（`.ino:234-240`，尤其 `:237`）：
     - 同样会在下一次 `freeGameMemory()` 中 double free。
     - 修复：`cart.chr_rom = nullptr;`。
  5. CHR 分配失败时只释放 CHR（`if (cart.chr_rom)` 此时必为 NULL），PRG 仍占用（`.ino:224-233`）：
     - 建议统一走清理逻辑：释放 PRG/CHR 并置空后再返回。
  6. `mapper_num` 的 `switch` 没有 `default` 错误处理（`.ino:243-261`）：
     - 不支持的 mapper 或 `mapper_xxx_create()` 返回 NULL 时仍会调用 `initEmulator()`；
     - `cart.mapper` 为空会在后续总线访问/PPU 初始化中崩溃。
     - 建议检查 `cart.mapper == NULL`，失败时释放 ROM、打印错误并返回文件列表。
  7. header 校验不足（`.ino:172-198`）：
     - 未检查 `readLen == 16`、未检查 `NES\x1A` magic；
     - 坏文件/截断文件可能继续按错误大小分配和读取。
  8. `exitGame()` / `freeGameMemory()` 的 mapper 释放不统一：
     - `exitGame()` 在 `.ino:611` 用 `heap_caps_free(cart.mapper)`，但各 mapper 都是 `malloc()` 创建的：
       - `mapper_000.cpp:57` / `mapper_000.cpp:87`
       - `mapper_001.cpp:335` / `mapper_001.cpp:389`
       - `mapper_002.cpp:83` / `mapper_002.cpp:119`
       - `mapper_003.cpp:72` / `mapper_003.cpp:119`
       - `mapper_004.cpp:417` / `mapper_004.cpp:467`
     - 建议使用对应的 `mapper_xxx_destroy()` 或 `free()`，并 `cart.mapper = nullptr;`；
     - `freeGameMemory()` 目前没有释放 mapper（destroy 代码被注释，`.ino:288-308`），建议把清理逻辑集中到一个地方，避免泄漏或重复释放。

### 8.2 P1：APU 功能与寄存器语义

#### 3. DMC 尚未实现，当前只有寄存器占位

- 位置：`apu.cpp:615-626`（`$4010-$4013` 写入）、`apu.cpp:631-632`、`apu.cpp:649-658`（`$4015` DMC 分支）、`apu.cpp:733-745`（状态读取）、`apu.cpp:479-480`（混音中 DMC 仍是注释）
- 现状：
  - `$4010` 只保存 `apu.dmc.control`；
  - `$4011` 只保存 `load_counter`；
  - `$4012/$4013` 只保存 `sample_addr/sample_len`；
  - `$4015` 的 DMC enable/restart/stop 还是 TODO；
  - `apu.dmc.bytes_remaining` 从未装填、递减；
  - 没有 DMC 采样地址生成、字节读取、移位、输出电平更新、循环/IRQ 逻辑。
- 影响：
  - 使用 DPCM/DMC 采样的游戏会缺失鼓声、人声或特殊音效；
  - 若游戏轮询 `$4015` bit4 等待样本结束，会一直等不到；
  - 若使用 DMC IRQ，当前也不会产生 CPU 中断。
- 实现提醒：
  - NTSC 采样率表可用 `{428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 108, 80, 54, 40}`；
  - `$4012` 的采样起始地址为 `$C000 + (data * 64)`，`$4013` 的字节长度为 `data * 16 + 1`；
  - 每个采样字节 8 bit，通常按 LSB first 输出，输出电平每次 ±2 并限制在 0..127；
  - 每次取字节需要从 PRG 地址空间读取（可用 `cart.mapper->cpu_read()` 或总线读取，注意不要误触 PPU/IO 副作用）；
  - `$4015` bit4：0 停止并清 `bytes_remaining`/IRQ；1 且当前未播放时按保存的地址/长度重新开始；
  - 播放结束时如果 `$4010` bit6=1 循环则重装地址/长度，否则停止，并在 `$4010` bit7=1 时置 DMC IRQ 标志；
  - 混音公式中补上 DMC 项，例如线性近似 `+ 110 * dmc_out` 后再 `>> 7`；
  - `$4011` 是 7 位输出电平，写 `data & 0x7F` 即可。

#### 4. `$4015` 写入错误修改 DMC IRQ 使能位

- 位置：`apu.cpp:659`
- 现状：`apu.dmc.I = apu.dmc_status;`
- 问题：
  - `$4015` bit4 只控制 DMC 播放使能，不是 DMC IRQ 使能；
  - DMC IRQ 使能来自 `$4010` bit7（`apu.dmc.I`）；
  - 现在写 `$4015` 会把 `apu.dmc.I` 覆盖成通道使能状态，导致 DMC IRQ 配置被破坏。
- 修改方向：删除 `apu.cpp:659`；DMC IRQ 使能只在 `$4010` 写入时更新。

#### 5. `$4015` 读取错误清除 DMC IRQ 标志

- 位置：`apu.cpp:726-747`，重点 `apu.cpp:744`
- 现状：读 `$4015` 时同时清了 `apu.frame_interrupt` 和 `apu.dmc.irq_flag`。
- 问题：真机读 `$4015` 只清 frame interrupt，**不清除 DMC IRQ 标志**。
- 修改方向：删除 `apu.cpp:744` 的 `apu.dmc.irq_flag = 0;`；DMC IRQ 标志应在 `$4015` bit4=0 停止 DMC、或 `$4010` 禁用 IRQ 等硬件规定路径下清除。

#### 6. APU IRQ 标志没有接到 CPU，且字段使用有误

- 位置：`apu.cpp:120-123`、`apu.cpp:367-373`
- 现状：
  - `apu_update_irq_flag()` 只写 `apu.irq_flag`，全工程没有读取 `apu.irq_flag` 去设置 `cpu.irq_pending`；
  - `apu_update_irq_flag()` 里用的是 `apu.dmc_interrupt`（`$4015` status 的 bit7），而不是独立的 `apu.dmc.irq_flag`；
  - `.ino` / `cpu.cpp` 里没有把 APU frame IRQ 或 DMC IRQ 接入 CPU IRQ；
  - `1u :00` 写法虽然等价于 0，但建议改成 `1u : 0u` 以免误读。
- 影响：
  - 依赖 APU frame IRQ 计时的游戏不会进 IRQ；
  - 后续 DMC 完成后，依赖 DMC IRQ 的游戏也不会得到中断。
- 修改方向：
  - 统一 DMC IRQ 状态字段：`apu_update_irq_flag()` 应基于 `apu.frame_interrupt || apu.dmc.irq_flag`（并按 `apu.dmc.I` 决定 DMC IRQ 是否允许触发）；
  - 接入 CPU 时要处理 APU IRQ 与 MMC3 IRQ 共享 `cpu.irq_pending` 的问题：
    - `mapper_004.cpp:373` 会直接 `cpu.irq_pending = 0`，`mapper_004.cpp:396` 会直接置 1；
    - 建议拆成 `mapper_irq` / `apu_irq` 两个来源做 OR，或提供统一的 IRQ 线更新函数，避免 APU ack 清掉 Mapper IRQ，反之亦然；
  - 四个 `$4017`/frame counter 时序目前按每帧 4 次近似，若接 frame IRQ 先保持“电平标志 + CPU 读取 `$4015` 清除”的语义。

#### 7. Pulse sweep 溢出时没有真正静音，且 reload/递减顺序有细微偏差

- 位置：`apu.cpp:239-289`（Pulse1）、`apu.cpp:291-341`（Pulse2）
- 现状：
  - 方式 A 已注释，只保留方式 B（这一点比之前“重复应用”状态好很多）；
  - 但目前 `if (target > 0x7FF || target < 8)` 里只有注释“静音，溢出保护”，没有真正把通道静音/标记无效；
  - reload/递减顺序在 `apu.cpp:278-287` / `:331-340`：当前先判断并应用 sweep，再处理 reload/decrement；硬件通常是先 reload/decrement，再在 divider 为 0 时更新 period。
- 影响：
  - 某些使用 sweep 的音效在高音/低音边界不会按真机静音，可能出现杂音或音高异常；
  - sweep 更新时机可能差一个 half-frame 节拍。
- 修改方向：
  - 增加 `sweep_mute`（或无效 period 标志）：当 `target > 0x7FF` 时置静音，直到下一次 `$4001/$4005` 或 `$4003/$4007` 重新配置/调整；
  - 按硬件顺序重排：reload flag 置位时重装 divider 并清 flag；否则 divider>0 时递减；之后若 divider==0 且 E=1、SSS!=0，再计算并应用 target；
  - 保持 Pulse1 negate 的 `- (period >> SSS) - 1` 与 Pulse2 的 `- (period >> SSS)` 区别不变。

#### 8. 三角波 `$4008` 写入缺少线性计数器重装

- 位置：`apu.cpp:581-583`
- 现状：`$4008` 写入只执行 `apu.triangle.control = data;`，没有 `apu.triangle.linear_restart = 1;`。
- 影响：游戏单独写 `$4008` 控制三角波时长时，线性计数器不会立即重装，可能晚一拍或出现低音拖尾异常。
- 修改方向：在 `$4008` 写入分支补 `apu.triangle.linear_restart = 1;`。
- 另有一个低优先级精度点：`apu.cpp:419-420` 把 `cur_period < 2` 的三角波直接当 inactive，`:450` 输出 0；真机在 period 0/1 时是保持当前阶梯输出而不是强制归零，若后续追求更准可一并处理。

### 8.3 P2：输出、清理与文档一致性

#### 9. I2S 输出相关

- 位置：`apu.cpp:88-118`
- 已正确的地方：
  - `apu.cpp:99` 已改为 `<< 8`，避免原先 `<< 10` 大量削波；
  - `apu.cpp:109` 已按 `apu_frame_n * 4` 写入，避免 798/799 帧尾部残留。
- 待整理：
  1. `apu.cpp:93-94` 注释仍写“左移 10 位”，与当前代码不一致，建议改成 `<< 8`；
  2. `apu.cpp:110-117` 短写只打印并丢弃剩余字节，若希望更稳可循环补齐或在短写时重新初始化 I2S；
  3. 当前输出是 `sample_buffer` 直接 `<< 8`，直流中心偏高（0..约 109，即 0..约 27904）；如果 I2S DAC/功放没有隔直电容，可能有直流偏置或轻微底噪。可考虑减中心再缩放，例如 `(sample - 55) * 450` 后限幅到 `-32768..32767`，但既然目前听感接近手机模拟器，这属于可选优化，不要和主修复混在一起。

#### 10. 发布前清理调试打印

- `apu.cpp:527`：五步模式的每拍打印，属于热路径，必须随五步实现一起删掉；
- 各 mapper 创建时仍有初始化打印：
  - `mapper_000.cpp:77`
  - `mapper_001.cpp:376`
  - `mapper_002.cpp:108`
  - `mapper_003.cpp:97`
  - `mapper_004.cpp:437`
- 这些不是每帧打印，但开源发布前建议统一改成可关闭的 `DEBUG` 宏或删除，避免串口日志干扰和启动耗时。

#### 11. 其他低优先级清理

- `bus.h:165-167` 的 `memory_write_word()` 只写了高字节，缺少低字节写入：
  - 当前栈操作已改成逐字节 push/pop，暂时没有触发；
  - 但作为公共内联函数是潜在 bug，建议补上 `memory_write_byte(address, data & 0xFF);`。
- `io.cpp:23-38` 的 `io_read()` 只处理 `$4015` 和 `$4016`，其他 `$4000-$4013` 读返回 0；多数游戏不读这些地址，但若要更接近真机，可按 open bus 返回高字节或 `0xFF`。
- `apu.cpp:122` 的 `1u :00` 建议写成 `1u : 0u`。

### 8.4 后续新功能提醒：存档

> 用户计划最后补存档；这里先记录实现边界，避免后期返工。

- 需要序列化的状态至少包括：
  - CPU：A/X/Y/SP/P/PC、`irq_pending`、NMI/IRQ 延迟计数、DMA 状态、内部 RAM（2KB）；
  - PPU：`v/t/x/w`、`ppu_count`、mask/ctrl/status、OAM 256B、VRAM/nametable、调色板、CHR RAM（若有）、镜像模式、sprite 0 hit/overflow 状态；
  - APU：`apu` 结构体中的各通道寄存器/当前 period/相位累加器/envelope/linear counter/length counter/status/IRQ 标志、`apu_audio_seg`/`apu_frame_n`/`apu_n_frac`（若不是每帧边界存档，需要明确音频相位如何处理）；
  - Mapper：Mapper0-4 的 bank 寄存器、PRG-RAM 保护、MMC3 IRQ counter/latch/reload/enable/nametable arrangement 等；
  - 卡带 SRAM（`save_ram[]`）和电池标志。
- 序列化结构建议使用固定宽度整数、带版本号和校验，不要直接保存指针；读档时校验长度和版本，失败时不要破坏当前运行状态。

### 8.5 当前已知设计边界（不是立即要修的 bug）

- PPU 为行级（scanline-level）实现，不是 dot-accurate：
  - 行内 mid-scanline 改卷轴/调色板、部分依赖精确 dot 的 sprite 0 hit 效果可能不一致；
  - 可支持大多数按扫描线切换的效果，但不能宣称逐 dot 精确。
- APU 按每视频帧 4 次 `apu_run()` 分段推进，不是逐 CPU 周期推进：
  - 四步/五步模式、frame IRQ、sweep 的时序都是帧内近似；
  - 满足可玩和大多数音色，后续若要更高精度再考虑按 CPU 周期推进 APU。
- I2S 阻塞把整体帧率锁在 60.0988fps 是当前设计选择，不是缺陷；文档/README 应写清楚“不跳帧、每帧完整渲染，scanline-level PPU”。