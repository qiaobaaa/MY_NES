#pragma once
#include <stdint.h>

#define VOLUME_CONTROL 52

#define APU_FRAME_DIVISOR 66u  //NTSC
#define APU_FRAME_RATE 60
// —— 可变帧长(798/799 交替)参数组 ——
// 真机 NTSC 帧率 60.0988Hz，每视频帧平均样本数 = 48000 / 60.0988 ≈ 798.685
// 用 Bresenham 分数累加(与 PPU 的 113/113/114 同款手法)让 N 在 798/799 间交替，
// 长期均值 798.685，帧周期 16.6394ms 与真机同源；固定 800 会慢 0.165%
#define SAMPLES_PER_FRAME_MAX 800      // 每帧样本数上限(48000/60)，缓冲按此静态分配
#define SAMPLES_INT  798               // 每帧样本数整数部分
#define SAMPLES_FRAC 685               // 小数部分 ×1000(798.685)，累加满 1000 进位 → 本帧用 799
#define CPU_CLOCK 1789773              //* APU phase clock (NTSC 1789773
#define NES_APU_SAMPLE_RATE 48000  // 与 i2s_example 验证过的 48k 保持一致

typedef struct PULSE {
	union {
        struct {
            uint8_t VVVV:4;          //Volume/Envelope divider(V)
			uint8_t C:1;             //Constant volume(C)   
			uint8_t L:1;             //Envelope loop/Length counter halt(L)     
			uint8_t DD:2;            //Duty(D)
        };
        uint8_t control;             //$4000/$4004  
    };
	union {
        struct {
            uint8_t SSS:3;           //Shift(S)
            uint8_t N:1;             //Negate(N)
			uint8_t PPP:3;           //Period(P)
			uint8_t E:1;             //Sweep unit: Enabled(E)
		};
        uint8_t sweep_unit;          //$4001/$4005          
    };
	uint8_t timer_low;               //Timer low(T)   $4002/$4006 
	union {
        struct {
            uint8_t TTT:3;           //Timer high(T)
			uint8_t LLLLL:5;         //Length counter load(L)
		};
        uint8_t trigger;             //$4003/$4007 
    };

	//状态值非本身
	uint8_t length_counter;

	uint8_t sweep_reload;
	uint8_t sweep_divider;
	uint16_t cur_period;
	//uint8_t linear_counter;
	//uint8_t linear_restart;

	uint8_t envelope_restart;
	uint8_t env_divider;    // 分频器（每节拍递减）
    uint8_t env_decay;      // 当前音量（0-15）

	uint32_t phase_acc;
} PULSE;

typedef struct TRIANGLE {
	union {
        struct {
            uint8_t RRRRRRR:7;       //Linear counter load(R)          
			uint8_t C:1;             //Length counter halt/Linear counter control(C)  
        };
        uint8_t control;             //$4008
    };                                                 
                                     //$4009 Unused
	uint8_t timer_low;               //Timer low(T)   $400A
	union {
        struct {
            uint8_t TTT:3;           //Timer high (T)     
			uint8_t LLLLL:5;         //Length counter load (L)
		};
        uint8_t trigger;             //$400B        
    };

	//状态机非本身寄存器读写
	uint8_t length_counter;
	uint8_t linear_counter;
	uint8_t linear_restart;
	uint16_t cur_period;
	uint32_t phase_acc;
} TRIANGLE;

typedef struct NOISE {
	union {
        struct {
            uint8_t VVVV:4;          //Volume/Envelope divider (V)    
			uint8_t C:1;             //Constant volume (C)
			uint8_t L:1;             //Envelope loop/Length counter halt (L)
			uint8_t Unused:2;    
        };
        uint8_t control;             //$400C
	};
                                     //$400D Unused                  
	union {
        struct {
            uint8_t PPPP:4;          //Noise period (P)
			uint8_t UNused:3;                
			uint8_t M:1;             //Periodic noise mode (M)
		};
        uint8_t mode;                //$400E     
    };
	union {
        struct {
            uint8_t UNUsed:3;
			uint8_t LLLLL:5;         //Length counter load (L)       
		};
        uint8_t len_counter;         //$400F            
    };

	union {
        struct {    
            uint16_t lfsr_d0:1;
            uint16_t lfsr_d1:1;
            uint16_t :4;
            uint16_t lfsr_d6:1;
            uint16_t :9;
        };
        uint16_t lfsr;
    };

	uint8_t length_counter;
    uint8_t envelope_restart;
	uint8_t env_divider;    // 分频器（每节拍递减）
    uint8_t env_decay;      // 当前音量（0-15）

	uint32_t lfsr_acc;
} NOISE;

typedef struct DMC {
	union {
        struct {
            uint8_t RRRR:4;          //Sample rate (R)     
			uint8_t Unused:2;
			uint8_t L:1;             //Loop (L)
			uint8_t I:1;             //sample-end IRQ enable (I)
        };
        uint8_t control;             //$4010
	};                      
	uint8_t load_counter:7;          //$4011
	uint8_t sample_addr;             //$4012 
	uint8_t sample_len;              //$4013

	uint8_t length_counter;
	uint8_t enable;
	uint16_t cur_address;
	uint8_t silence;
	uint16_t bytes_remaining;
	uint16_t bits_remaining;
	uint16_t timer_period;
	uint8_t dmc_out;
	uint32_t timer_acc;
	uint8_t shift_reg; 
	uint8_t cur_sample;
	uint8_t irq_flag;
} DMC;


typedef struct APU {
	PULSE pulse1;
	PULSE pulse2;
	TRIANGLE triangle;
	NOISE noise;
	DMC dmc;
	uint8_t master_control;          //$4015 (write)
	uint8_t master_status;           //$4015 (read)
	union {
        struct {
            uint8_t pulse1_status:1;        /*  write:Enable pulse1 channels   read:length counter of pulse1 */
            uint8_t pulse2_status:1;        /*  write:Enable pulse2 channels   read:length counter of pulse2 */
            uint8_t triangle_status:1;      /*  write:Enable triangle channels read:length counter of triangle */
            uint8_t noise_status:1;         /*  write:Enable noise channels    read:length counter of noise */
            uint8_t dmc_status:1;           /*  write:Enable dmc channels      read:dmc active */
            uint8_t open_bus:1;
            uint8_t frame_interrupt:1;      /*  frame interrupt (F) only read */
            uint8_t dmc_interrupt:1;        /*  DMC interrupt (I) only read */
        };                                  
        uint8_t status;                     /*  Status ($4015) 
                                                The status register is used to enable and disable individual channels, 
                                                control the DMC, and can read the status of length counters and APU interrupts. */
    };
	union {
        struct {
            uint8_t unused:6;
            uint8_t irq_inhibit_flag:1;
            uint8_t mode:1;
        };                                  
        uint8_t frame_counter;      //$4017      
    };
	uint32_t counter;
	uint8_t irq_flag;
	// NES 混音域缓冲：无符号 8bit 单声道(2A03 混音公式输出域 0~255)，立体声/16bit 展开在 apu.cpp 传输域完成
	// 尺寸按上限分配：实际每帧只用前 apu_frame_n 个(798/799)，尾部几格闲置
	//uint8_t sample_buffer[SAMPLES_PER_FRAME_MAX];
} APU;

extern APU apu;

void apu_register_write(uint16_t addr, uint8_t data);
uint8_t apu_register_read(uint16_t addr, uint8_t data);
uint8_t apu_read_status();

void apu_init();  //apu初始化
void apu_run();   //以帧为单位
void apu_audio_init();  //I2S 音频输出初始化（改到 ROM 加载完成后调用，见 initEmulator）
void apu_audio_deinit();  //关闭 I2S（退出游戏回菜单时调用，停掉 BCLK/LRC 翻转，还 SD 卡读取窗口干净）
