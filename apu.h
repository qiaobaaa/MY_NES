#pragma once
#include <stdint.h>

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
} DMC;


typedef struct APU {
	PULSE pulse1;
	PULSE pulse2;
	TRIANGLE triangle;
	NOISE noise;
	DMC dmc;
	uint8_t master_control;          //$4015 (write)
	uint8_t master_status;           //$4015 (read)
	uint8_t frame_counter;           //$4017
} APU;

extern APU apu;

void apu_register_write(uint16_t addr, uint8_t data);
uint8_t apu_register_read(uint16_t addr, uint8_t data);
