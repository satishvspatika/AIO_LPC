
//#include "board.h"
#include "fsl_gpio.h"
#include "pin_mux.h"
#include "clock_config.h"
#include "stdio.h"
#include <string.h>
#include "globals.h"
#include "fsl_usart.h"
#include "fsl_common.h"
#include "fsl_iocon.h"
#include "fsl_swm.h"
#include "pin_mux.h"
#include "fsl_i2c.h"
#include "fsl_adc.h"
#include "fsl_clock.h"
#include "fsl_power.h"
#include <stdbool.h>
#include "LPC845.h"
#include "fsl_sctimer.h"
#include "fw845_app.h"
#include "fw845_recv.h"


uint32_t deviceAddress = 0x01U;

#define SCTIMER_CLK_FREQ CLOCK_GetFreq(kCLOCK_Fro)


gpio_pin_config_t gpio_output_config = {
		kGPIO_DigitalOutput, 0,
};

gpio_pin_config_t gpio_input_config = {
		kGPIO_DigitalInput,
};

//I2CM_XFER_T  XITC_I2C_IDT;
i2c_master_transfer_t XITC_I2C_IDT;
i2c_master_transfer_t XITC_I2C_TH;


adc_result_info_t adcResultInfoStruct;
adc_config_t adcConfigStruct;
adc_conv_seq_config_t adcConvSeqConfigStruct;

int chr1,chr2, chr3;

//////////////////////////////////////////////

extern volatile uint32_t soft_clock_ticks;	//CTRL v1.11 software clock, defined with the RTC watch
static volatile uint8_t s_time_unconfirmed;	//CTRL v1.12, defined with the RTC watch

/* Wind pulses (CTRL v1.14). Up to v1.13 the SCT counted every rising edge on PIO0_19 in hardware,
 * however short. On 001903 (13 Nov) with a mains supply connected and the cups still, it counted
 * about 200,000 a slot (55-85 m/s) while the debounced rain count on the same pin saw 0: the
 * "pulses" were spikes of well under a millisecond. Now the pin is sampled every 1 ms and a new level
 * counts only once it has been seen WIND_DEBOUNCE_MS samples running; a pulse is a confirmed rise.
 * The fastest real wind (30 m/s = 120 pulses/s, 2 per revolution) gives levels of about 4 ms, so
 * real pulses are all counted; anything shorter than about 1 ms is not. */
#define WIND_DEBOUNCE_MS	2
static volatile uint32_t s_wind_pulses;
static uint8_t s_wind_level, s_wind_seen;

static inline void wind_sample_1ms(void)
{
	uint8_t now = (uint8_t)GPIO_PinRead(GPIO, LPC845_PORT, RF_PIN);
	if(now == s_wind_level){
		s_wind_seen = 0;
	}
	else if(++s_wind_seen >= WIND_DEBOUNCE_MS){
		s_wind_level = now;
		s_wind_seen = 0;
		if(now){
			s_wind_pulses++;
		}
	}
}

/* CTRL v1.17: counts the 1 ms ticks, so the main loop feeds the watchdog only while they come. With
 * the tick stopped, rain debounce, the clock read and the LPC1768 heartbeat cut all stop too, and a
 * loop that kept feeding would hide it for ever; now the watchdog restarts the chip in about 60 s. */
static volatile uint32_t s_systick_ms;

void SysTick_Handler(void)
{
	s_systick_ms++;

	/* if TICKRATE_HZ is (1000)	i.e., 1000 ticks per second
	 *   this handler will be activated every 1 ms
	 *   in other words, the time base is 1 ms	 */

	wind_sample_1ms();

	if(!timer0_ovf_2ms_tx_en){
		tc0_2ms--;
		if(!tc0_2ms){
			tc0_2ms = TC0_MAX_2MS_UART;
		}
	}

	tc1_5ms--;
	if(!tc1_5ms){
		tc1_5ms = TC1_MAX_5MS_RF;
		debounce_rfpin();

		//A wake-up needs a real key press, not a brief dip on COL2
		if(GPIO_PinRead(GPIO, LPC845_PORT, UI_COL_PIN) == USER_ACTIVE){
			if(wake_key_low_cnt < WAKE_KEY_SAMPLES){
				wake_key_low_cnt++;
			}
			else{
				wake_key_pressed = 1;
			}
		}
		else{
			wake_key_low_cnt = 0;
			wake_key_pressed = 0;
		}
	}

	tc3_100ms--;
	if(!tc3_100ms){
		tc3_100ms = TC3_MAX_100MS;
		timer3_ovf_100ms = 1;
	}

	tc4_10s--;
	if(!tc4_10s){
		tc4_10s = TC4_MAX_10S;
		timer4_ovf_10s = 1;
	}


	tc2_1s--;
	if(!tc2_1s){
		tc2_1s = TC2_MAX_1S;
		read_pulse_counts_in_1sec();
		timer2_ovf_uart = 1;
		soft_clock_ticks++;			//CTRL v1.11: seconds for the software clock
	}

}


/* The rain count lives only in RAM. A crash, watchdog or firmware-update restart leaves RAM as it
 * was, so a copy here, with a check value, carries it across. Power loss or a brown-out doesn't, and
 * the LPC1768 then returns the total from its records ($T), as before. The rain day it belongs to is
 * kept too, so it can't carry into the next day. */
#define RAIN_KEEP_MAGIC 0x52414B31UL
typedef struct {
	uint32_t magic;
	uint32_t slot_tips;
	uint32_t day_tips;
	uint32_t day_key;
	uint32_t restored;
	uint32_t check;
} rain_keep_t;
__attribute__((section(".noinit"))) static rain_keep_t s_rain_keep;
static uint32_t s_rain_day_key;		//Rain day the total belongs to: 0 = not known

static uint32_t rain_keep_check(const rain_keep_t *k)
{
	return ~(k->magic ^ (k->slot_tips * 3U) ^ (k->day_tips * 5U) ^ (k->day_key * 7U) ^ (k->restored * 11U));
}

/* The rain day a time belongs to, by its closing date: after 08:30 that's tomorrow */
static uint32_t rain_day_key_now(void)
{
	uint8_t dd = Present_Date_Time.date, mm = Present_Date_Time.month, yy = Present_Date_Time.year;
	if(yy < 24){
		return 0;	//No believable clock
	}
	if((((Present_Date_Time.hour*60) + Present_Date_Time.minute) / REC_INTERVAL) > RAIN_CLOSE_SLOT){
		Next_Date(&dd, &mm, &yy);
	}
	return ((uint32_t)Present_Date_Time.century << 24) | ((uint32_t)yy << 16) | ((uint32_t)mm << 8) | dd;
}

static void rain_keep_save(void)
{
	rain_keep_t k;
	__disable_irq();
	k.slot_tips = rf_val;
	__enable_irq();
	k.magic = RAIN_KEEP_MAGIC;
	k.day_tips = rain_day_tips;
	k.day_key = s_rain_day_key;
	k.restored = rain_total_restored;
	k.check = rain_keep_check(&k);
	__disable_irq();
	s_rain_keep = k;
	__enable_irq();
}

/* At start-up, after the counts were zeroed */
static void rain_keep_restore(uint32_t reset_bits)
{
	rain_keep_t k = s_rain_keep;
	if((reset_bits & 0x09U) == 0 && k.magic == RAIN_KEEP_MAGIC && k.check == rain_keep_check(&k)){
		rf_val = (int)k.slot_tips;
		rain_day_tips = k.day_tips;
		s_rain_day_key = k.day_key;
		rain_total_restored = k.restored;
	}
}

void store_data()
{
	int i,m;
	uint8_t close_dd = Present_Date_Time.date;
	uint8_t close_mm = Present_Date_Time.month;
	uint8_t close_yy = Present_Date_Time.year;

	m = ((Present_Date_Time.hour*60) + Present_Date_Time.minute) / REC_INTERVAL ;

	//After 08:30 this sample belongs to the rain day closing tomorrow
	if(m > RAIN_CLOSE_SLOT){
		Next_Date(&close_dd, &close_mm, &close_yy);
	}

	//A wrong clock (year 00 after the RTC lost power) must not look like a new rain day
	static uint8_t day_started = 0;
	if ((Present_Date_Time.year >= 24) &&
			((Day_Samples[gi_cur_blk].dd != close_dd) ||
			(Day_Samples[gi_cur_blk].mm != close_mm) ||
			(Day_Samples[gi_cur_blk].yy != close_yy) ||
			(Day_Samples[gi_cur_blk].cc != Present_Date_Time.century))){

		gi_cur_blk++;
		gi_cur_blk %= MAX_DAY_BLOCKS_RF;
		Day_Samples[gi_cur_blk].dd = close_dd;
		Day_Samples[gi_cur_blk].mm = close_mm;
		Day_Samples[gi_cur_blk].yy = close_yy;
		Day_Samples[gi_cur_blk].cc = Present_Date_Time.century;
		//CUM_RF only restarts on a real change of rain day (08:45), not on the first slot after
		//a restart: that total may already hold what the LPC1768 returned
		uint32_t close_key = ((uint32_t)Present_Date_Time.century << 24) | ((uint32_t)close_yy << 16) | ((uint32_t)close_mm << 8) | close_dd;
		if(day_started || (s_rain_day_key != 0 && s_rain_day_key != close_key)){
			rain_day_tips = 0;
			rain_total_restored = 1;	//A new day has nothing to restore
		}
		day_started = 1;

		/*	for(i=0; i<LOG_INTERVAL_1MIN_RF; i++){
			Day_Samples[gi_cur_blk].rf_1min[i] = 0xFF;
		}*/

		for(i=0; i<LOG_INTERVAL_15MIN_RF; i++){
			Day_Samples[gi_cur_blk].rf_15min[i] = 0xFFFF;
		}
	}

	m = (m + RAIN_INDEX_SHIFT) % LOG_INTERVAL_15MIN_RF;	//sample 0 = 08:45, sample 95 = 08:30

	//Take the count and clear it as one step: a tip arriving in between must not be lost
	__disable_irq();
	int slot_tips = rf_val;
	rf_val = 0;
	__enable_irq();

	Day_Samples[gi_cur_blk].rf_15min[m] = slot_tips; //15 minute RF data stored in structure
	rain_day_tips += slot_tips;
	s_rain_day_key = rain_day_key_now();
	rain_keep_save();
	Day_Samples[gi_cur_blk].bat_adc_15min[m] = bat1_adc;
	//for testing
	Day_Samples[gi_cur_blk].wd[m] = present_wd;
	Day_Samples[gi_cur_blk].temperature[m] = present_temperature;
	Day_Samples[gi_cur_blk].humidity[m] = present_humid;
	Day_Samples[gi_cur_blk].ws[m] = present_avg_ws;
	Day_Samples[gi_cur_blk].ws_sec[m] = present_ws_sec_cnt;
	//for testing

	/*	Day_Samples[gi_cur_blk].wd[m] = present_wd;
	Day_Samples[gi_cur_blk].temperature[m] = present_temperature;
	Day_Samples[gi_cur_blk].humidity[m] = present_humid;
	Day_Samples[gi_cur_blk].ws[m] = present_avg_ws;
	Day_Samples[gi_cur_blk].ws_sec[m] = present_ws_sec_cnt;
	 */

	//	Last_Rec_Date_Time.century = Present_Date_Time.century;
	Last_Rec_Date_Time.year = Present_Date_Time.year;
	Last_Rec_Date_Time.month = Present_Date_Time.month;
	Last_Rec_Date_Time.date = Present_Date_Time.date;
	Last_Rec_Date_Time.hour = Present_Date_Time.hour;
	Last_Rec_Date_Time.minute = Present_Date_Time.minute;

	last_rf = Day_Samples[gi_cur_blk].rf_15min[m];
	last_rec_temperature = Day_Samples[gi_cur_blk].temperature[m];
	last_rec_humid = Day_Samples[gi_cur_blk].humidity[m];
	last_rec_ws = Day_Samples[gi_cur_blk].ws[m];
	last_rec_wd = Day_Samples[gi_cur_blk].wd[m];
	last_rec_ws_sec = Day_Samples[gi_cur_blk].ws_sec[m];

}



int get_cur_blk(){
	int blk;
	int match=0;
	uint8_t close_dd = Get_Data_For_Date_Time.date;
	uint8_t close_mm = Get_Data_For_Date_Time.month;
	uint8_t close_yy = Get_Data_For_Date_Time.year;

	//Blocks are labelled by rain-day closing date
	if(((Get_Data_For_Date_Time.hour*60 + Get_Data_For_Date_Time.minute)/REC_INTERVAL) > RAIN_CLOSE_SLOT){
		Next_Date(&close_dd, &close_mm, &close_yy);
	}

	for(blk=0; blk<MAX_DAY_BLOCKS_RF; blk++){
		if ((Day_Samples[blk].dd == close_dd) &&
				(Day_Samples[blk].mm == close_mm) &&
				(Day_Samples[blk].yy == close_yy) &&
				(Day_Samples[blk].cc == Get_Data_For_Date_Time.century)){

			match = 1;
			break;
		}
	}
	if(!match){
		gi_rec_blk_found = 0;
		return(0xFFFF);
	}
	//return(6);
	else{
		gi_rec_blk_found = 1;
		return(blk);
	}

}


/* A crash restarts straight away instead of waiting for the watchdog */
void HardFault_Handler(void)
{
	NVIC_SystemReset();
}

/* The stack grows down towards the end of RAM's variables. A known pattern at that edge shows if it
 * ever got there. The rest of the free area is filled too, so a probe can read the deepest use. */
#define STACK_FILL_WORD		0xA5A5A5A5UL
#define STACK_GUARD_WORDS	16

extern uint32_t _noinit_end;

static void stack_guard_init(void)
{
	uint32_t *p = &_noinit_end;
	uint32_t *sp = (uint32_t *)__get_MSP();
	while(p < (sp - 16)){
		*p++ = STACK_FILL_WORD;
	}
}

static void stack_guard_check(void)
{
	const volatile uint32_t *p = &_noinit_end;
	for(int i = 0; i < STACK_GUARD_WORDS; i++){
		if(p[i] != STACK_FILL_WORD){
			NVIC_SystemReset();
		}
	}
}

/* CTRL v1.18: after a counted tip, rises for RF_HOLDOFF_CALLS more calls (5 ms each: 500 ms) are the
 * same tip (the bucket rebounding, the magnet passing the reed again): not counted. A 10 ms stable
 * rise was counted however soon after the last one. Real tips are at least ~1.5 s apart (0.25 mm
 * bucket at 600 mm/h). Same rule as the ESP32 units (AIO9 7.02). */
#define RF_HOLDOFF_CALLS	100
static uint8_t s_rf_holdoff;

void debounce_rfpin(void)
{
	//GPIO_PinRead(GPIO_Type *base, uint32_t port, uint32_t pin)
	//rfpin_newstate = Chip_GPIO_GetPinState(LPC_GPIO_PORT, 0, RF_PIN);

	rfpin_newstate = GPIO_PinRead(GPIO, LPC845_PORT, RF_PIN);
	if(s_rf_holdoff){
		s_rf_holdoff--;
	}

	if(rfpin_newstate != rfpin_prevstate){
		rfpin_debouncecnt = MAX_RF_DEBCNT;
		rfpin_prevstate = rfpin_newstate;
	}
	else if (rfpin_debouncecnt){
		rfpin_debouncecnt--;
		if(rfpin_debouncecnt == 0){
			// count on the rising edge if old state and new are different
			if(rfpin_newstate != rfpin_oldstate){
				rfpin_oldstate = rfpin_newstate;
				//if(rfpin_newstate == 1)
				if((rfpin_newstate == 1) && (s_rf_holdoff == 0)){
					s_rf_holdoff = RF_HOLDOFF_CALLS;
					if(calib_mode == 0)
						rf_val++;
					else
						calib_rf++;
				}

			}
		}
	}
}




void Pin_init()
{
	GPIO_PortInit(GPIO, LPC845_PORT);
	GPIO_PinInit(GPIO, LPC845_PORT, RF_PIN, &gpio_input_config);
	GPIO_PinInit(GPIO, LPC845_PORT, RF_PIN_ALT, &gpio_input_config);
	GPIO_PinInit(GPIO, LPC845_PORT, UI_COL_PIN, &gpio_input_config);
	GPIO_PinInit(GPIO, LPC845_PORT, LPC1768_PWR_STDN, &gpio_output_config);
	GPIO_PinInit(GPIO, LPC845_PORT, SIM7600_PWR_STDN, &gpio_output_config);
	GPIO_PinInit(GPIO, LPC845_PORT, LCD_PWR_STDN, &gpio_output_config);

	GPIO_PinInit(GPIO, LPC845_PORT, UI_ROW_PIN, &gpio_input_config);
}


void row2_input_configuration()
{

	//	GPIO_PortInit(GPIO, LPC845_PORT);
	GPIO_PinInit(GPIO, LPC845_PORT, UI_ROW_PIN, &gpio_input_config);

}


void row2_output_configuration()
{
	//	GPIO_PortInit(GPIO, LPC845_PORT);
	GPIO_PinInit(GPIO, LPC845_PORT, UI_ROW_PIN, &gpio_output_config);

	GPIO_PortClear(GPIO, LPC845_PORT, 1u << UI_ROW_PIN);


}


//One UART buffer serves all frames: don't overwrite a frame that is still being sent
//(a full frame takes about 140 ms at 9600 baud)
static void wait_tx_idle(void)
{
	volatile uint32_t guard = 2000000;
	while(pAck_xmit && guard){
		guard--;
	}
}


/* Slot wake delay in seconds (v1.15): see "Late slot wake" below */
#define SLOT_WAKE_DEFAULT_S    30U
#define SLOT_WAKE_MIN_S        10U
#define SLOT_WAKE_MAX_S        55U
static volatile uint8_t slot_wake_s = SLOT_WAKE_DEFAULT_S;

/* v1.15: $Sccyymmddhhmmss; only with 14 digits, ';' after them and a real date and time */
static bool set_time_cmd_ok(const char *b)
{
	for(int k = 2; k < 16; k++){
		if(b[k] < '0' || b[k] > '9'){
			return false;
		}
	}
	if(b[16] != ';'){
		return false;
	}
	int cc = (b[2]-'0')*10 + (b[3]-'0');
	int mo = (b[6]-'0')*10 + (b[7]-'0');
	int dd = (b[8]-'0')*10 + (b[9]-'0');
	int hh = (b[10]-'0')*10 + (b[11]-'0');
	int mi = (b[12]-'0')*10 + (b[13]-'0');
	int ss = (b[14]-'0')*10 + (b[15]-'0');
	return cc == 20 && mo >= 1 && mo <= 12 && dd >= 1 && dd <= 31 && hh <= 23 && mi <= 59 && ss <= 59;
}

void decode_command(void)
{

	if (uart_recv_state == CMD_RECVD){
		chr1 = gc_recv_buf[1];
		chr2 = gc_recv_buf[2];

		switch(chr1){

		//Request From LPC1765 to get particular date&time $RFGccyymmddhhmnss;
		case 'G':
			Get_Data_For_Date_Time.century = ((gc_recv_buf[2]-'0')*10 + (gc_recv_buf[3]-'0'));
			Get_Data_For_Date_Time.year = ((gc_recv_buf[4]-'0')*10 + (gc_recv_buf[5]-'0'));
			Get_Data_For_Date_Time.month = ((gc_recv_buf[6]-'0')*10 + (gc_recv_buf[7]-'0'));
			Get_Data_For_Date_Time.date = ((gc_recv_buf[8]-'0')*10 + (gc_recv_buf[9]-'0'));
			Get_Data_For_Date_Time.hour = ((gc_recv_buf[10]-'0')*10 + (gc_recv_buf[11]-'0'));
			Get_Data_For_Date_Time.minute = ((gc_recv_buf[12]-'0')*10 + (gc_recv_buf[13]-'0'));
			Get_Data_For_Date_Time.sec = ((gc_recv_buf[14]-'0')*10 + (gc_recv_buf[15]-'0'));
			gi_get_rec = 1;
			break;


		case 'W':{									//v1.15: $W<seconds>; slot wake delay (see slot_wake_s)
			uint32_t v = 0;
			int k = 2;
			for(; k < 5 && gc_recv_buf[k] >= '0' && gc_recv_buf[k] <= '9'; k++){
				v = v*10 + (uint32_t)(gc_recv_buf[k]-'0');
			}
			if(k > 2 && gc_recv_buf[k] == ';' && v >= SLOT_WAKE_MIN_S && v <= SLOT_WAKE_MAX_S){
				slot_wake_s = (uint8_t)v;
			}
			break;
		}

		case 'S':
			//v1.15: a damaged $S (a byte lost or changed on the cable) used to set whatever it held
			if(!set_time_cmd_ok(gc_recv_buf)){
				break;
			}
			Set_Date_Time.century = ((gc_recv_buf[2]-'0')*10 + (gc_recv_buf[3]-'0'));
			Set_Date_Time.year = ((gc_recv_buf[4]-'0')*10 + (gc_recv_buf[5]-'0'));
			Set_Date_Time.month = ((gc_recv_buf[6]-'0')*10 + (gc_recv_buf[7]-'0'));
			Set_Date_Time.date = ((gc_recv_buf[8]-'0')*10 + (gc_recv_buf[9]-'0'));
			Set_Date_Time.hour = ((gc_recv_buf[10]-'0')*10 + (gc_recv_buf[11]-'0'));
			Set_Date_Time.minute = ((gc_recv_buf[12]-'0')*10 + (gc_recv_buf[13]-'0'));
			Set_Date_Time.sec = ((gc_recv_buf[14]-'0')*10 + (gc_recv_buf[15]-'0'));

			Set_Time();

			Present_Date_Time.century = Set_Date_Time.century;
			Present_Date_Time.year = Set_Date_Time.year;
			Present_Date_Time.month = Set_Date_Time.month;
			Present_Date_Time.date = Set_Date_Time.date;
			Present_Date_Time.hour = Set_Date_Time.hour;
			Present_Date_Time.minute = Set_Date_Time.minute;
			Present_Date_Time.sec = Set_Date_Time.sec;
			s_time_unconfirmed = 0;		//v1.12: set from the server, GPS or by hand
			break;

		case 'C':
			calib_mode = 1;
			calib_rf = 0;
			//Safety stop if the LPC1768 never ends it (it stops at 5 minutes itself): tips must
			//not keep going to the calibration counter instead of the rain total
			calib_timeout_min = (Present_Date_Time.minute + 6) % 60;
			break;

		case 'c':
			calib_mode = 0;
			calib_rf = 0;
			calib_timeout_min = 0;
			break;

		case 'R':									//Erase Data: restart the rain-day total
			rain_day_tips = 0;
			rain_total_restored = 1;
			s_rain_day_key = rain_day_key_now();
			break;

		case 'T':									//$T<tips>; total stored before this restart. Adds once only
			if(!rain_total_restored){
				uint32_t stored_tips = 0;
				for(int k = 2; k < 12 && gc_recv_buf[k] >= '0' && gc_recv_buf[k] <= '9'; k++){
					stored_tips = stored_tips*10 + (gc_recv_buf[k]-'0');
				}
				rain_day_tips += stored_tips;
				rain_total_restored = 1;
				s_rain_day_key = rain_day_key_now();
			}
			break;

		case 'H':									//LPC1768 heartbeat: still making progress
			time_since_reset_interval = 0;
			break;

		case 'U':{									//New firmware arriving from the LPC1768's SD card
			char reply[64];
			bool restart_now = false;
			time_since_reset_interval = 0;
			fw845_recv_command(gc_recv_buf, reply, sizeof(reply), &restart_now);
			wait_tx_idle();
			strcpy(gc_xmit_buf, reply);
			xmit_ptr = gc_xmit_buf;
			pAck_xmit = 1;
			LPC845_UART0->INTENSET = kUSART_TxReady;
			if(restart_now){
				wait_tx_idle();
				NVIC_SystemReset();	//The bootloader installs it
			}
			break;
		}

		case 'n':									//User active
			if((chr2 & 4) || (chr2 == '4')){
				GPIO_PortClear(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN); //turn on 5V
			}
			if((chr2 & 2) || (chr2 == '2')){
				GPIO_PortClear(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN); //turn on 3.8V modem
			}
			break;

		case 'f':
			if((chr2 & 4) || (chr2 == '4')){
				GPIO_PortSet(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN); //turn off 5V
			}
			if((chr2 & 2) || (chr2 == '2')){
				GPIO_PortSet(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN); //turn off 3.8V modem
			}

			if((chr2 & 1) || (chr2 == '1')){
				time_since_reset_interval = 0;
				GPIO_PortSet(GPIO, LPC845_PORT, 1u << LPC1768_PWR_STDN);
				GPIO_PortSet(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);
				GPIO_PortSet(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN);
				//	GPIO_PortClear(GPIO, LPC845_PORT, 1u << UI_ROW_PIN);

				row2_output_configuration();
				sleep_holdoff_100ms = SLEEP_HOLDOFF_100MS;
			}
			break;

		default:
			break;
		}

		uart_recv_state = WAITING_FOR_STX;
	}

}



void USART0_IRQHandler(void)
{
	char c;
	//A received byte runs this too, so check the transmitter has room: writing while it's full
	//overwrites a byte still waiting to go out
	if((LPC845_UART0->INTENSET & kUSART_TxReady) && (LPC845_UART0->STAT & kUSART_TxReady)){
		if(*xmit_ptr != '\0'){
			LPC845_UART0->TXDAT = *xmit_ptr;
			xmit_ptr++;
		}

		else{
			LPC845_UART0->INTENCLR = kUSART_TxReady;
			timer0_ovf_2ms_tx_en = 0;
			pAck_xmit = 0;
		}
	}

	if(LPC845_UART0->STAT & kUSART_RxReady){
		c = LPC845_UART0->RXDAT;
		switch(uart_recv_state){
		case WAITING_FOR_STX:
			if(c == '$'){
				gc_recv_buf[0] = '$';
				recv_cnt = 1;
				uart_recv_state = RECEIVING_CMD;
			}
			break;
		case RECEIVING_CMD:
			if(c == '$')
				recv_cnt = 1;
			else{
				gc_recv_buf[recv_cnt++] = c;
			}
			//if(c == '\n')
			if(c == ';')
				uart_recv_state = CMD_RECVD;
			if(recv_cnt >= RBUF_SIZE)
				uart_recv_state = WAITING_FOR_STX;
			break;
		case CMD_RECVD:
			break;
		default:
			break;
		}
	}

}








void Init_UART_I2C_ADC_Pins(void)
{
	/* Enables clock for IOCON.: enable */
	CLOCK_EnableClock(kCLOCK_Iocon);
	/* Enables clock for switch matrix.: enable */
	CLOCK_EnableClock(kCLOCK_Swm);

	/* USART0_TXD connect to P0_25 */
	SWM_SetMovablePinSelect(SWM0, kSWM_USART0_TXD, kSWM_PortPin_P0_25);

	/* USART0_RXD connect to P0_24 */
	SWM_SetMovablePinSelect(SWM0, kSWM_USART0_RXD, kSWM_PortPin_P0_24);



	SWM_SetMovablePinSelect(SWM0, kSWM_USART1_RXD, kSWM_PortPin_P0_23);


	//*iocon_pio17 = (1 << 7);

	/*
	IOCON->PIO[IOCON_INDEX_PIO0_17] = (1 << 7);
	IOCON->PIO[IOCON_INDEX_PIO0_18] = (1 << 7);
	IOCON->PIO[IOCON_INDEX_PIO0_21] = (1 << 7);
	 */

	/* I2C0_SDA connect to P0_11 */
	SWM_SetFixedPinSelect(SWM0, kSWM_I2C0_SDA, true);

	/* I2C0_SCL connect to P0_10 */
	SWM_SetFixedPinSelect(SWM0, kSWM_I2C0_SCL, true);


	/* I2C0_SDA connect to P0_11 */
	//	SWM_SetMovablePinSelect(SWM0, kSWM_I2C1_SDA, kSWM_PortPin_P0_20);
	SWM_SetMovablePinSelect(SWM0, kSWM_I2C1_SDA, kSWM_PortPin_P0_20);


	/* I2C0_SCL connect to P0_10 */
	//	SWM_SetMovablePinSelect(SWM0, kSWM_I2C1_SCL, kSWM_PortPin_P0_22);
	SWM_SetMovablePinSelect(SWM0, kSWM_I2C1_SCL, kSWM_PortPin_P0_22);

	// Configure the SWM



	//	SWM_SetFixedPinSelect(SWM0, kSWM_ADC_CHN9, true);
	IOCON->PIO[IOCON_INDEX_PIO0_21] = 0x80;
	IOCON->PIO[IOCON_INDEX_PIO0_18] = 0x80;
	IOCON->PIO[IOCON_INDEX_PIO0_17] = 0x80;


	SWM_SetFixedPinSelect(SWM0, kSWM_ADC_CHN5, true);
	SWM_SetFixedPinSelect(SWM0, kSWM_ADC_CHN8, true);
	SWM_SetFixedPinSelect(SWM0, kSWM_ADC_CHN9, true);



	/* Disable clock for switch matrix. */


	CLOCK_DisableClock(kCLOCK_Swm);
}



void USART0_Init(void)
{
	usart_config_t config;

	/* Default config by using USART_GetDefaultConfig():
	 * config.baudRate_Bps = 9600U;
	 * config.parityMode = kUSART_ParityDisabled;
	 * config.stopBitCount = kUSART_OneStopBit;
	 * config.bitCountPerChar = kUSART_8BitsPerChar;
	 * config.loopback = false;
	 * config.enableRx = false;
	 * config.enableTx = false;
	 * config.syncMode = kUSART_SyncModeDisabled;
	 */
	USART_GetDefaultConfig(&config);
	config.baudRate_Bps = 9600;
	config.enableRx = true;
	config.enableTx = true;

	/* Initialize the USART with configuration. */
	USART_Init(LPC845_UART0, &config, LPC845_UART0_CLK_FREQ);


	// USART_EnableInterrupts(LPC845_UART0, kUSART_RxReadyInterruptEnable );//kUSART_RxReady
	//	USART_EnableInterrupts(LPC845_UART0, kUSART_RxReady );

	//	NVIC_EnableIRQ(LPC845_UART0_IRQn);
	USART_EnableInterrupts(LPC845_UART0, kUSART_RxReadyInterruptEnable);
	EnableIRQ(LPC845_UART0_IRQn);

}


void USART1_Init(void)
{
	usart_config_t config;

	/* Default config by using USART_GetDefaultConfig():
	 * config.baudRate_Bps = 9600U;
	 * config.parityMode = kUSART_ParityDisabled;
	 * config.stopBitCount = kUSART_OneStopBit;
	 * config.bitCountPerChar = kUSART_8BitsPerChar;
	 * config.loopback = false;
	 * config.enableRx = false;
	 * config.enableTx = false;
	 * config.syncMode = kUSART_SyncModeDisabled;
	 */
	USART_GetDefaultConfig(&config);
	config.baudRate_Bps = 9600;
	config.enableRx = true;
	config.enableTx = true;

	/* Initialize the USART with configuration. */
	USART_Init(LPC845_UART1, &config, LPC845_UART1_CLK_FREQ);


	// USART_EnableInterrupts(LPC845_UART0, kUSART_RxReadyInterruptEnable );//kUSART_RxReady
	//	USART_EnableInterrupts(LPC845_UART0, kUSART_RxReady );

	//	NVIC_EnableIRQ(LPC845_UART0_IRQn);
	USART_EnableInterrupts(LPC845_UART1, kUSART_RxReadyInterruptEnable);
	EnableIRQ(LPC845_UART1_IRQn);

}



void I2C0_init(void)
{

	i2c_master_config_t masterConfig;

	/*
	 * masterConfig.debugEnable = false;
	 * masterConfig.ignoreAck = false;
	 * masterConfig.pinConfig = kI2C_2PinOpenDrain;
	 * masterConfig.baudRate_Bps = 100000U;
	 * masterConfig.busIdleTimeout_ns = 0;
	 * masterConfig.pinLowTimeout_ns = 0;
	 * masterConfig.sdaGlitchFilterWidth_ns = 0;
	 * masterConfig.sclGlitchFilterWidth_ns = 0;
	 */

	I2C_MasterGetDefaultConfig(&masterConfig);

	/* Change the default baudrate configuration */
	masterConfig.baudRate_Bps = I2C_BAUDRATE;

	/* Initialize the I2C master peripheral */
	I2C_MasterInit(I2C_MASTER, &masterConfig, I2C_MASTER_CLOCK_FREQUENCY);

}


void I2C1_init(void)
{

	i2c_master_config_t masterConfig1;

	I2C_MasterGetDefaultConfig(&masterConfig1);

	masterConfig1.baudRate_Bps = I2C_BAUDRATE1;

	I2C_MasterInit(I2C_MASTER1, &masterConfig1, I2C_MASTER_CLOCK_FREQUENCY1);

}


/*
void read_wd_val(void){
	int i,j;
	for (i=0; i<9; i++)
		i2c_clkval[i] = 0;

	float wd;

	char wd_cmd[6]; //={0x02,0x90,0x00};

	wd_cmd[0] = 0x0C;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<1000;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	wd_cmd[1] = 0x0D;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<1000;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	wd = ((i2c_clkval1[0]<<8) | (i2c_clkval1[1]));
//	wd	= ((i2c_clkval1[0])*256) + (i2c_clkval1[1]);


//	  int ang_hi = _getRegister(_RAWANGLEAddressMSB);
//	  int ang_lo = _getRegister(_RAWANGLEAddressLSB);

//	wd  = i2c_clkval1[0] * 22.5 + i2c_clkval1[1] * 0.087890625;
	wd = wd * 0.087;

//	wd = (int) wd;

//	PRINTF("WD = %d\r\n", wd);

	PRINTF("Wind Direction = %03d.%02d \r\n", ((int)wd * 1000)/1000, (int)(wd * 1000) % 1000);


	for(i=0;i<100;i++)
		for(j=0;j<200;j++);
}

 */

/*
void read_wd_val(void){
	int i,j;
	for (i=0; i<9; i++)
		i2c_clkval[i] = 0;

	float wd;
	long revolutions = 0;   // number of revolutions the encoder has made
	double position = 0;    // the calculated value the encoder is at
	double output;          // raw value from AS5600
	long lastOutput;        // last output from AS5600

	char wd_cmd[6]; //={0x02,0x90,0x00};

	wd_cmd[0] = 0x0C;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	wd_cmd[1] = 0x0D;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	wd = ((i2c_clkval1[0]<<8) | (i2c_clkval1[1]));
//	wd	= ((i2c_clkval1[0])*256) + (i2c_clkval1[1]);

	  if ((lastOutput - wd) > 2047 )        // check if a full rotation has been made
	    revolutions++;
	  if ((lastOutput - wd) < -2047 )
	    revolutions--;

	  position = revolutions * 4096 + wd;   // calculate the position the the encoder is at based off of the number of revolutions

	  //Serial.println(position);

	  lastOutput = wd;                      // save the last raw value for the next loop

	PRINTF("WD = %02d.%02d \r\n", ((int)temperature1 * 100)/100, (int)(temperature1 * 100) % 100);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);
}

 */


/* Temperature and humidity (CTRL v1.9). Two sensors are fitted in the field at address 0x40, as in
 * the TWS845 project: HDC1080 (device ID 0x1050) and HDC2022/HDC2080 (0x07D0). The first byte of
 * register 0xFF tells them apart. Before v1.9 only the HDC2022/2080 sequence was sent, so an HDC1080
 * read as 0. Bytes are unsigned now: a reading byte of 0x80 or more used to come out negative. */
volatile uint8_t th_sensor_id = 0;		//first device ID byte seen: 0x10 HDC1080, 0x07 HDC2022/2080 (probe)
volatile uint32_t th_reads_failed = 0;	//reads with no answer (probe)

static status_t th_transfer(uint8_t *data, size_t size, i2c_direction_t dir)
{
	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = data;
	XITC_I2C_TH.dataSize = size;
	XITC_I2C_TH.direction = dir;
	return I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);
}

static void th_delay(int outer, int inner)
{
	for(volatile int i = 0; i < outer; i++)
		for(volatile int j = 0; j < inner; j++);
}

void read_th_val(void)
{
	uint8_t cmd[4];
	uint8_t b[4] = {0, 0, 0, 0};

	//Device ID: point at 0xFF and read its first byte
	cmd[0] = 0xFF;
	uint8_t id = 0;
	if(th_transfer(cmd, 1, kI2C_Write) != kStatus_Success){
		//No sensor (every TRG unit, or a TWS cable fault). CTRL v1.10: give up here. v1.9 went on
		//through about 0.1 s of waits every 10 s, during which a second command from the LPC1768
		//(the $f7 that follows $f4 by 100 ms at sleep) was lost: the receive buffer holds one.
		th_sensor_id = 0;
		present_temperature = 0;
		present_humid = 0;
		th_reads_failed++;
		I2C1_init();
		return;
	}
	th_transfer(&id, 1, kI2C_Read);
	th_sensor_id = id;
	bool hdc1080 = (id == 0x10);

	//Configure and start a measurement
	if(hdc1080){
		cmd[0] = 0x02; cmd[1] = 0x10; cmd[2] = 0x00;	//config: temperature and humidity in sequence, 14 bit
		th_transfer(cmd, 3, kI2C_Write);
	}
	else{
		cmd[0] = 0x0E; cmd[1] = 0x70; cmd[2] = 0x0F; cmd[3] = 0x00;	//as before (HDC2022/2080)
		th_transfer(cmd, 4, kI2C_Write);
	}
	th_delay(800, 20);

	//Point at the readings (for the HDC1080 this also triggers the conversion), wait, read 4 bytes
	cmd[0] = 0x00; cmd[1] = 0x01;
	th_transfer(cmd, 2, kI2C_Write);
	th_delay(800, 200);		//about 40 ms; the HDC1080 needs about 13 ms for both readings. The old empty
							//loops were removed by -Os, so it got no wait at all
	th_transfer(b, 4, kI2C_Read);
	memcpy(i2c_clkval1, b, 4);

	if(hdc1080){
		//MSB first. The TWS845 project subtracts 902 (about 2.3 C) from the HDC1080 temperature;
		//kept so both builds report the same
		uint32_t t = ((uint32_t)b[0] << 8) | b[1];
		present_temperature = (t > 902) ? t - 902 : 0;
		present_humid = ((uint32_t)b[2] << 8) | b[3];
	}
	else{
		//LSB first
		present_temperature = ((uint32_t)b[1] << 8) | b[0];
		present_humid = ((uint32_t)b[3] << 8) | b[2];
	}

	if((present_temperature == 0) || (present_humid == 0)){
		th_reads_failed++;
		I2C1_init();
	}
}

/*
void read_th_val(void)
{

//	int temperature, humidity;
//	float temperature1, humidity1;

	int i, j;
	char hdc_nor_cmd[6]; //={0x02,0x90,0x00};

	hdc_nor_cmd[0] = 0x0E;
	hdc_nor_cmd[1] = 0x70;
	hdc_nor_cmd[2] = 0x0F;
	hdc_nor_cmd[3] = 0x00;

	i2c_clkval1[0]= 0;
	i2c_clkval1[1]= 0;
	i2c_clkval1[2]= 0;
	i2c_clkval1[3]= 0;

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &hdc_nor_cmd[0];
	XITC_I2C_TH.dataSize = 4;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);


	for(i=0;i<800;i++)
		for(j=0;j<20;j++);

	hdc_nor_cmd[0] = 0x00;

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &hdc_nor_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);


	hdc_nor_cmd[0] = 0x01;

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &hdc_nor_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	hdc_nor_cmd[0] = 0x02;

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &hdc_nor_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[2];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	hdc_nor_cmd[0] = 0x03;

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &hdc_nor_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = HDC_DEV_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[3];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);


	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	present_temperature	= ((i2c_clkval1[1])*256) + (i2c_clkval1[0]);
	present_humid	= ((i2c_clkval1[3])*256) + (i2c_clkval1[2]);


//	temperature1 = ((float)present_temperature/65536) * 165 - 40;
//	humidity1 = ((float)present_humid/65534) * 100;


//	PRINTF("Temperature = %02d.%02d \r\n", ((int)temperature1 * 100)/100, (int)(temperature1 * 100) % 100);
//	PRINTF("HUMIDITY = %02d.%02d \r\n", ((int)humidity1 * 100)/100, (int)(humidity1 * 100) % 100);

	for(i=0;i<100;i++)
		for(j=0;j<100;j++);
}
 */

//   result = I2C_MasterReadBlocking(base, xfer->data, xfer->dataSize, xfer->flags);
//   result = I2C_MasterWriteBlocking(base, xfer->data, xfer->dataSize, xfer->flags);

static volatile uint8_t s_rtc_raw_sec = 0;	//last raw seconds register, halt bit included
static volatile uint16_t s_rtc_last_ok_ticks = 0;	//100 ms ticks since the last good RTC read
volatile uint32_t rtc_kicks = 0;			//times a stopped RTC was started again (read by probe)

/* Software clock (CTRL v1.11). Bench 2026-11-12: an old CTRL board's RTC never ran (time frozen at
 * every set), so no slot boundary ever came. When the RTC doesn't answer for 3 s, or its seconds
 * stay still through two restarts, this chip keeps the time itself from its 1 s SysTick count and
 * says so in its status frame (bits 8-9 of the reset-status field). Present_Date_Time is then set by
 * $S as before and moved on here; the RTC is still read, kicked once a minute, and taken back (with
 * this time written into it) once its seconds have moved 10 times running. The SysTick comes from
 * the internal FRO (about +-1%): up to about 9 s per slot, which the LPC1768 corrects from the
 * server whenever it is 90 s or more off. */
#define RTC_OK				0
#define RTC_FAULT_NO_ANSWER	1		//no good read for 3 s
#define RTC_FAULT_STUCK		2		//answers, but its seconds don't move after two restarts
#define RTC_BACK_SECS		10U		//seconds seen moving in a row before the RTC is trusted again
#define RTC_FAULT_KICK_TICKS	600U	//in fault: restart attempts once a minute, not every 3 s
volatile uint8_t rtc_state = RTC_OK;
volatile uint32_t soft_clock_ticks = 0;	//SysTick seconds (written in the interrupt)
volatile uint32_t soft_clock_secs = 0;	//seconds kept by the software clock (read by probe)
volatile uint32_t rtc_faults = 0;		//times the software clock took over (read by probe)
static uint32_t s_soft_ticks_used = 0;
static uint8_t s_stuck_kicks = 0;		//restarts in a row that didn't get the seconds moving
static uint8_t s_rtc_good_secs = 0;		//in fault: RTC second changes seen in a row

/* The software clock's time lives only in RAM. Like the rain count (rain_keep), a copy with a check
 * value carries it across a restart that keeps RAM: a CTRL update, the watchdog, a crash. Not
 * across power loss or a brown-out (RAM is gone), nor a reset-pin restart (the ROM loader route or
 * a probe: the copy could be minutes old). The fault state comes back with it, so the dead RTC's
 * frozen time is never copied over it in the 3-6 s before the fault would be found again. The time
 * comes back short by the restart itself (about 9 s for an update): the server corrects that. */
#define CLOCK_KEEP_MAGIC 0x434C4B31UL		//'CLK1'
typedef struct {
	uint32_t magic;
	xDateTime_def time;
	uint8_t state;
	uint32_t check;
} clock_keep_t;
__attribute__((section(".noinit"))) static clock_keep_t s_clock_keep;
volatile uint32_t clock_keeps_restored = 0;	//restarts that took the software time back (read by probe)

/* CTRL v1.12. After power loss, a dead RTC still answers with the time it froze at (001903,
 * 2026-11-12 16:32: 15:49, 43 minutes back). For the 3-6 s before it is found stuck that looked like
 * a good time: the LPC1768's scheduler stepped back, then ran the 16:30 slot again once the time was
 * put right. So after any start that doesn't bring the software time back, no time is given (year 0)
 * until the RTC's seconds are seen moving (about 1 s on a good RTC) or the LPC1768 sets it ($S). */
static volatile uint8_t s_time_unconfirmed = 0;
volatile uint32_t time_unconfirmed_starts = 0;	//starts that waited for a moving RTC (read by probe)

static uint32_t clock_keep_check(const clock_keep_t *k)
{
	const uint8_t *t = (const uint8_t *)&k->time;
	uint32_t sum = k->magic ^ ((uint32_t)k->state * 0x9E3779B1UL);
	for(uint32_t i = 0; i < sizeof(k->time); i++){
		sum = (sum * 31U) + t[i];
	}
	return ~sum;
}
volatile uint32_t bad_clock_wakes = 0;		//safety-net wakes with an invalid clock (read by probe)

/* Late slot wake (845-v1.7). The slot is still closed at the boundary (store_data), but an LPC1768
 * that is off is powered this long after it, not at once: the server takes nothing before +62 s, and
 * it used to sit through a 55 s hold. The modem boots with its rail and needs about 16-18 s to answer
 * and 20-27 s to register (bench logs, 2026-11-08), so 30 s still leaves it registered by +62 s.
 * v1.15: set by the LPC1768 ($W<seconds>;), so it can be tuned without another CTRL release. The
 * LPC1768 (v6.9.55 build 12 on) asks for its own value at every boot and sees the one in force in
 * every status frame (bits 10-15 of the reset-status field), so it puts it right after any CTRL
 * restart. This firmware starts at 30 s, as v1.7-v1.14: with an older LPC1768, which never sends $W,
 * nothing changes. Accepted only within SLOT_WAKE_MIN_S..SLOT_WAKE_MAX_S: the modem needs time to
 * register before +62 s, and the LPC1768 must still be woken well inside the slot. (Defined near
 * decode_command, which sets it.) */
static volatile uint8_t late_wake_pending = 0;
static volatile uint16_t late_wake_ticks = 0;
volatile uint32_t late_wakes = 0;			//slot wakes made late (read by probe)

/* 845-v1.8: a slot is closed once. The LPC1768 sets this clock from the server; set back across a
 * boundary (10:16:02 to 10:15:50), the minute became :15 again and the slot closed a second time,
 * writing over its stored rain count with the few seconds of tips since the first close. Those
 * tips now stay counted for the next slot. A clock set back further closes the earlier slots
 * again, as before: their times were wrong. */
static uint32_t last_closed_slot = 0;
volatile uint32_t repeat_closes = 0;		//boundaries not closed again (read by probe)

static uint32_t slot_key_now(void)
{
	uint32_t k = (uint32_t)Present_Date_Time.century * 100u + Present_Date_Time.year;
	k = k * 13u + Present_Date_Time.month;
	k = k * 32u + Present_Date_Time.date;
	k = k * 24u + Present_Date_Time.hour;
	return k * 4u + Present_Date_Time.minute / 15u;
}
volatile uint32_t rtc_i2c_resets = 0;		//times I2C0 was reset after a failed RTC transfer (read by probe)

/* Seen on the bench (2026-11-07): I2C0 jams with a START requested that never completes
 * (MSTCTL=2, MSTPENDING=0) while both bus lines are high. Every RTC transfer then fails and, before
 * 845-v1.5, the zeros left in the buffer became the time (2000-00-00), so no slot boundary came
 * until this chip restarted. Turning the I2C0 master off and setting it up again clears it. */
static void rtc_i2c_recover(void)
{
	rtc_i2c_resets++;
	I2C_MASTER->CFG = 0;
	I2C0_init();
}

volatile uint8_t rtc_was_halted = 0;	//v1.12: halt bit found set at start (read by probe)

void init_ext_rtc(void){
	int i, j;

	//Only start the RTC if it is stopped (bit 7 of register 0). Writing the seconds on every
	//restart lost up to 59 seconds of real time each time.
	i2c_clkval[0]= 0;		// start address is 0
	i2c_clkval[1]= 0;
	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[0];
	XITC_I2C_IDT.dataSize = 1;
	XITC_I2C_IDT.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT);

	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[1];
	XITC_I2C_IDT.dataSize = 1;
	XITC_I2C_IDT.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT);

	if(i2c_clkval[1] & 0x80){
		rtc_was_halted = 1;		//v1.12: stopped while off, so the time it holds is old
		i2c_clkval[0]= 0;
		i2c_clkval[1] &= 0x7F;
		XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
		XITC_I2C_IDT.flags = 0;
		XITC_I2C_IDT.data = &i2c_clkval[0];
		XITC_I2C_IDT.dataSize = 2;
		XITC_I2C_IDT.direction = kI2C_Write;
		I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT);
	}

	for(i=0;i<100;i++)
		for(j=0;j<100;j++);

	Get_Time();
}


/* RTC_CHECK_BEGIN */
/* CTRL v1.16. A read that the RTC acknowledged can still carry a wrong byte (I2C0 is the bus that
 * jams while the modem is on). Before this, a time with today's date was taken whatever its hour and
 * minute: one flipped bit could show a slot boundary that wasn't there, close the slot early under
 * a wrong time and wake the LPC1768 for it.
 *  - rtc_bcd_ok: every register must be real BCD within its range, or the read isn't a time at all.
 *  - rtc_step_ok: the time must follow the one we hold, 0 to RTC_STEP_MAX_S seconds on (the clock is
 *    read every 100 ms). Anything else (a set clock, a first read, a long wait) is taken only when a
 *    second read says the same (rtc_reads_agree). */
#define RTC_STEP_MAX_S	3
static int rtc_bcd_ok(const uint8_t *r)	//r[0..6] = registers 0-6, halt bit and 12/24 bit already masked
{
	static const uint8_t lo[7] = {0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00};
	static const uint8_t hi[7] = {0x59, 0x59, 0x23, 0xFF, 0x31, 0x12, 0x99};
	for(int i = 0; i < 7; i++){
		if(i == 3){
			continue;		//week day: not used
		}
		if((r[i] & 0x0F) > 9 || (r[i] >> 4) > 9 || r[i] < lo[i] || r[i] > hi[i]){
			return 0;
		}
	}
	return 1;
}

static long rtc_day_secs(const xDateTime_def *t)
{
	return ((long)t->hour * 60L + t->minute) * 60L + t->sec;
}

static int rtc_same_day(const xDateTime_def *a, const xDateTime_def *b)
{
	return a->date == b->date && a->month == b->month && a->year == b->year;
}

/* now: the time held; rd: the time just read; next_day: the day after now's */
static int rtc_step_ok(const xDateTime_def *now, const xDateTime_def *rd, const xDateTime_def *next_day)
{
	long d;
	if(rtc_same_day(now, rd)){
		d = rtc_day_secs(rd) - rtc_day_secs(now);
	}
	else if(rtc_same_day(next_day, rd)){
		d = rtc_day_secs(rd) + 86400L - rtc_day_secs(now);
	}
	else{
		return 0;
	}
	return d >= 0 && d <= RTC_STEP_MAX_S;
}

/* Two reads one after the other: the same day, hour and minute, at most a second apart */
static int rtc_reads_agree(const xDateTime_def *a, const xDateTime_def *b)
{
	long d = rtc_day_secs(b) - rtc_day_secs(a);
	return rtc_same_day(a, b) && d >= 0 && d <= 1;
}
/* RTC_CHECK_END */
volatile uint32_t rtc_bad_fields = 0;		//reads that weren't a real date and time (read by probe)
volatile uint32_t rtc_steps_refused = 0;	//times not taken: a second read didn't agree (read by probe)
static uint8_t s_rtc_fields_ok = 0;		//the last good read held a real date and time

int Get_Cur_Date_Time(xDateTime_def *DateTime)
{
	int i;

	for (i=0; i<9; i++)		//Version C
		i2c_clkval[i] = 0;

	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[0];
	XITC_I2C_IDT.dataSize = 1;		// start address and data for register 0
	XITC_I2C_IDT.direction = kI2C_Write;

	if(I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT) != kStatus_Success){
		rtc_i2c_recover();
		return 0;
	}

	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[1];
	XITC_I2C_IDT.dataSize = 8;		// start address and data for register 0
	XITC_I2C_IDT.direction = kI2C_Read;

	//A failed read leaves zeros in the buffer: they must never become the time (845-v1.5)
	if(I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT) != kStatus_Success){
		rtc_i2c_recover();
		return 0;
	}
	s_rtc_last_ok_ticks = 0;

	//v1.16: the watch below still sees this read (halt bit, seconds moving); whether it is a time
	//Get_Time can use is a separate matter
	{
		uint8_t r[7];
		memcpy(r, &i2c_clkval[1], 7);
		r[0] &= 0x7F;		//halt bit
		r[2] &= 0x3F;		//12/24 hour bits
		s_rtc_fields_ok = (uint8_t)rtc_bcd_ok(r);
		if(!s_rtc_fields_ok){
			rtc_bad_fields++;
		}
	}

	DateTime->year		= (i2c_clkval[7]/16)*10+(i2c_clkval[7]%16);
	DateTime->month	= (i2c_clkval[6]/16)*10+(i2c_clkval[6]%16);
	DateTime->date		= (i2c_clkval[5]/16)*10+(i2c_clkval[5]%16);

	i2c_clkval[3]	&= 0x3F;	// remove unwanted bits
	DateTime->hour		= (i2c_clkval[3]/16)*10+(i2c_clkval[3]%16);

	DateTime->minute	= (i2c_clkval[2]/16)*10+(i2c_clkval[2]%16);

	s_rtc_raw_sec = i2c_clkval[1];	//kept with the halt bit (bit 7) for rtc_watch_100ms
	i2c_clkval[1]	&= 0x7F;	// remove unwanted bits
	DateTime->sec	= (i2c_clkval[1]/16)*10+(i2c_clkval[1]%16);
	return 1;
}

/* RTC watch (845-v1.5). A DS1338 without a working coin cell can lose its time on a supply dip
 * while this chip keeps running. It then sits stopped (halt bit set) at 00:00:00: the minute never
 * changes, no slot boundary comes, and the station goes silent until someone presses DSP.
 *  1. A stopped RTC (halt bit set, or seconds not moving for 3 s) is started again at once, so
 *     the minute moves and the next boundary wakes the LPC1768, which sets the time from the
 *     tower or the server. The same as what already happens after a power-on.
 *  2. While the clock is invalid (year below 24, or no good read for 60 s) and the LPC1768 has been off for 15 minutes,
 *     wake it as a scheduled wake anyway, so a clock that can't be started is still reported
 *     and set. A valid clock never takes this path. */
#define RTC_STUCK_TICKS        30U		//3 s of 100 ms ticks
#define BAD_CLOCK_WAKE_TICKS   9000U	//15 minutes of 100 ms ticks
#define RTC_NO_READ_TICKS      600U		//60 s without one good RTC read: the time can't be trusted

static void rtc_kick(void)
{
	uint8_t buf[2];
	buf[0] = 0;							//register 0: seconds and halt bit
	buf[1] = s_rtc_raw_sec & 0x7F;		//same seconds, halt bit clear: oscillator runs
	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &buf[0];
	XITC_I2C_IDT.dataSize = 2;
	XITC_I2C_IDT.direction = kI2C_Write;
	if(I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT) != kStatus_Success){
		rtc_i2c_recover();
	}
}

/* One second on, with the carries (Next_Date for the day, month and year) */
static void clock_add_second(xDateTime_def *t)
{
	if(++t->sec < 60){
		return;
	}
	t->sec = 0;
	if(++t->minute < 60){
		return;
	}
	t->minute = 0;
	if(++t->hour < 24){
		return;
	}
	t->hour = 0;
	Next_Date(&t->date, &t->month, &t->year);
	if(t->year > 99){
		t->year = 0;
		t->century++;
	}
}

/* From the 100 ms block: while the RTC is out, the seconds counted by SysTick move the time on */
static void soft_clock_100ms(void)
{
	uint32_t now = soft_clock_ticks;
	uint32_t n = now - s_soft_ticks_used;
	s_soft_ticks_used = now;
	if(rtc_state == RTC_OK || Present_Date_Time.year < 24){
		s_clock_keep.magic = 0;		//RTC in charge (it keeps the time over a restart), or nothing to keep
		return;		//RTC in charge, or no time to keep yet (the safety-net wake gets one)
	}
	while(n-- > 0){
		clock_add_second(&Present_Date_Time);
		soft_clock_secs++;
	}
	clock_keep_t k;
	k.magic = CLOCK_KEEP_MAGIC;
	k.time = Present_Date_Time;
	k.state = rtc_state;
	k.check = clock_keep_check(&k);
	s_clock_keep = k;
}

/* At start-up, after init_ext_rtc's first read. reset_bits: SYSRSTSTAT (POR 0x01, EXTRST 0x02,
 * BOD 0x08 mean RAM can't be trusted for the time) */
static bool clock_keep_restore(uint32_t reset_bits)
{
	clock_keep_t k = s_clock_keep;
	s_clock_keep.magic = 0;
	if((reset_bits & 0x0BU) != 0 || k.magic != CLOCK_KEEP_MAGIC || k.check != clock_keep_check(&k) ||
			k.time.year < 24 || k.time.year > 99 || k.time.month < 1 || k.time.month > 12 ||
			k.time.date < 1 || k.time.date > 31 || k.time.hour > 23 || k.time.minute > 59 || k.time.sec > 59 ||
			(k.state != RTC_FAULT_NO_ANSWER && k.state != RTC_FAULT_STUCK)){
		return false;
	}
	Present_Date_Time = k.time;
	rtc_state = k.state;
	clock_keeps_restored++;
	return true;
}

static void rtc_watch_100ms(void)
{
	static uint8_t last_raw_sec = 0xFF;
	static uint8_t same_ticks = 0;
	static uint16_t bad_clock_ticks = 0;

	//Judged only on a read that worked this tick (845-v1.6). Failed reads leave an old seconds value:
	//counted as "stuck" they started the RTC from up to 3 s back, which across a minute change moved
	//the clock nearly a minute forward, and a set halt bit was written again every 100 ms. Reads
	//that keep failing are the safety net's job below.
	bool read_ok = (s_rtc_last_ok_ticks == 0);
	if(s_rtc_last_ok_ticks < 0xFFFF){
		s_rtc_last_ok_ticks++;		//cleared by every good read
	}
	static uint16_t same_ticks_long = 0;	//same_ticks stops at 255: the once-a-minute limit needs more
	if(read_ok){
		if(s_rtc_raw_sec != last_raw_sec){
			if(last_raw_sec != 0xFF && !(s_rtc_raw_sec & 0x80)){
				if(s_time_unconfirmed == 1){
					s_time_unconfirmed = 0;	//v1.12: a moving RTC's time can be given out again
				}
				s_stuck_kicks = 0;			//moving: any earlier restart worked
				if(rtc_state != RTC_OK && s_rtc_good_secs < 255){
					s_rtc_good_secs++;
				}
			}
			last_raw_sec = s_rtc_raw_sec;
			same_ticks = 0;
			same_ticks_long = 0;
		}
		else{
			if(same_ticks < 255){
				same_ticks++;
			}
			if(same_ticks_long < 0xFFFF){
				same_ticks_long++;
			}
			if(same_ticks >= RTC_STUCK_TICKS){
				s_rtc_good_secs = 0;
			}
		}
		bool want_kick = (s_rtc_raw_sec & 0x80) || (same_ticks >= RTC_STUCK_TICKS);
		if(want_kick && (rtc_state == RTC_OK || same_ticks_long >= RTC_FAULT_KICK_TICKS)){
			rtc_kick();
			rtc_kicks++;
			same_ticks = 0;
			same_ticks_long = 0;
			last_raw_sec = 0xFF;
			if(s_stuck_kicks < 255){
				s_stuck_kicks++;
			}
			if(rtc_state == RTC_OK && s_stuck_kicks >= 2){
				rtc_state = RTC_FAULT_STUCK;
				rtc_faults++;
			}
		}
	}
	else{
		s_rtc_good_secs = 0;
		if(rtc_state == RTC_OK && s_rtc_last_ok_ticks >= RTC_STUCK_TICKS){
			rtc_state = RTC_FAULT_NO_ANSWER;
			rtc_faults++;
		}
	}

	//The RTC works again: it takes over, carrying on from the software clock's time
	if(rtc_state != RTC_OK && s_rtc_good_secs >= RTC_BACK_SECS){
		s_rtc_good_secs = 0;
		s_stuck_kicks = 0;
		if(Present_Date_Time.year >= 24){
			Set_Date_Time = Present_Date_Time;
			Set_Time();
		}
		rtc_state = RTC_OK;
	}

	//Safety-net wake: only while there is no valid time at all (the software clock keeps one, v1.11)
	bool clock_bad = (Present_Date_Time.year < 24) ||
			(rtc_state == RTC_OK && s_rtc_last_ok_ticks >= RTC_NO_READ_TICKS);
	if(clock_bad && GPIO_PinRead(GPIO, LPC845_PORT, LPC1768_PWR_STDN)){
		if(++bad_clock_ticks >= BAD_CLOCK_WAKE_TICKS){
			bad_clock_ticks = 0;
			bad_clock_wakes++;
			time_since_reset_interval = 0;
			GPIO_PortSet(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN);	//unattended: LCD stays off
			wake_reason = 'S';
			GPIO_PortClear(GPIO, LPC845_PORT, 1u << LPC1768_PWR_STDN);
			GPIO_PortClear(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);
			row2_input_configuration();
		}
	}
	else{
		bad_clock_ticks = 0;
	}
}


void Get_Time()
{

	// (v1.16: the loop counters that were here are gone with the wait they no longer made)

	next_date.date = Present_Date_Time.date;
	next_date.month = Present_Date_Time.month;
	next_date.year = Present_Date_Time.year;

	Next_Date(&next_date.date, &next_date.month, &next_date.year);

	if(!Get_Cur_Date_Time(&rtc_read_date)){
		return;		//keep the last good time; I2C0 was reset for the next read
	}
	if(rtc_state != RTC_OK){
		return;		//software clock in charge: the read only feeds rtc_watch_100ms (v1.11)
	}
	if(s_time_unconfirmed){
		return;		//v1.12: not yet seen moving, so it may be a dead RTC's frozen time
	}


	if(!s_rtc_fields_ok){
		return;		//v1.16: not a real date and time (see rtc_bcd_ok)
	}

	//v1.16: taken at once only if it follows the time held (see rtc_step_ok). Before, any time with
	//today's or tomorrow's date was.
	if(rtc_step_ok(&Present_Date_Time, &rtc_read_date, &next_date)){
		Present_Date_Time.date = rtc_read_date.date;
		Present_Date_Time.month = rtc_read_date.month;
		Present_Date_Time.year = rtc_read_date.year;
		Present_Date_Time.hour = rtc_read_date.hour;
		Present_Date_Time.minute = rtc_read_date.minute;
		Present_Date_Time.sec = rtc_read_date.sec;
	}
	else{
		//Anything else (just set, first read after a start, a long wait): only if a second read
		//says the same
		if(!Get_Cur_Date_Time(&rtc_read_date_copy)){
			return;
		}
		if(s_rtc_fields_ok && rtc_reads_agree(&rtc_read_date, &rtc_read_date_copy)){
			Present_Date_Time.date = rtc_read_date_copy.date;
			Present_Date_Time.month = rtc_read_date_copy.month;
			Present_Date_Time.year = rtc_read_date_copy.year;
			Present_Date_Time.hour = rtc_read_date_copy.hour;
			Present_Date_Time.minute = rtc_read_date_copy.minute;
			Present_Date_Time.sec = rtc_read_date_copy.sec;
		}
		else{
			rtc_steps_refused++;
		}
	}

}


void Next_Date(uint8_t *Nd, uint8_t *Nm, uint8_t *Ny)
{
	int no_of_days[14] = { 29, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	int prev_mm;

	*Nd = *Nd + 1;

	if ((*(Ny) % 4 == 0) && (*Nm == 2)) {
		prev_mm = 0;
	} else {
		prev_mm = *Nm;
	}
	if (*Nd > no_of_days[prev_mm]) {
		*Nd = 1;
		*Nm = *Nm + 1;
		if (*Nm > 12) {
			*Nm = 1;
			*Ny = *Ny + 1;
		}
	}

}



/*
void Get_Time(xDateTime_def *DateTime)
{
	int i;
	for (i=1; i<9; i++)
		i2c_clkval[i] = 0;

	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[0];
	XITC_I2C_IDT.dataSize = 1;		// start address and data for register 0
	XITC_I2C_IDT.direction = kI2C_Write;

	I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT);


	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[1];
	XITC_I2C_IDT.dataSize = 8;		// start address and data for register 0
	XITC_I2C_IDT.direction = kI2C_Read;


	I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT);

	DateTime->year		= (i2c_clkval[7]/16)*10+(i2c_clkval[7]%16);
	DateTime->month	= (i2c_clkval[6]/16)*10+(i2c_clkval[6]%16);
	DateTime->date		= (i2c_clkval[5]/16)*10+(i2c_clkval[5]%16);

	i2c_clkval[3]	&= 0x3F;	// remove unwanted bits
	DateTime->hour		= (i2c_clkval[3]/16)*10+(i2c_clkval[3]%16);

	DateTime->minute	= (i2c_clkval[2]/16)*10+(i2c_clkval[2]%16);

	i2c_clkval[1]	&= 0x7F;	// remove unwanted bits
	DateTime->sec	= (i2c_clkval[1]/16)*10+(i2c_clkval[1]%16);
}
 */


void Set_Time()
{
	i2c_clkval[0]= 0;		// start address
	i2c_clkval[1]= ((Set_Date_Time.sec)/10)*16+((Set_Date_Time.sec)%10);	// bit 7 clear keeps the clock running

	i2c_clkval[2]= ((Set_Date_Time.minute)/10)*16+((Set_Date_Time.minute)%10);
	i2c_clkval[3]= ((Set_Date_Time.hour)/10)*16+((Set_Date_Time.hour)%10);
	i2c_clkval[4]= 1; // ignore the week day presently;
	i2c_clkval[5]= ((Set_Date_Time.date)/10)*16+((Set_Date_Time.date)%10);
	i2c_clkval[6]= ((Set_Date_Time.month)/10)*16+((Set_Date_Time.month)%10);
	//xNewDateTime->year -= 2000;
	i2c_clkval[7]= ((Set_Date_Time.year)/10)*16+((Set_Date_Time.year)%10);
	i2c_clkval[8]= 0;	// do not opt for anything


	XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
	XITC_I2C_IDT.flags = 0;
	XITC_I2C_IDT.data = &i2c_clkval[0];
	XITC_I2C_IDT.dataSize = 9;		// start address and data for register 0
	XITC_I2C_IDT.direction = kI2C_Write;

	if(I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT) != kStatus_Success){
		rtc_i2c_recover();				//the time from the LPC1768 must not be lost: one more try
		XITC_I2C_IDT.slaveAddress = IDT_DEV_ADDR;
		XITC_I2C_IDT.flags = 0;
		XITC_I2C_IDT.data = &i2c_clkval[0];
		XITC_I2C_IDT.dataSize = 9;
		XITC_I2C_IDT.direction = kI2C_Write;
		if(I2C_MasterTransferBlocking(I2C_MASTER, &XITC_I2C_IDT) != kStatus_Success){
			rtc_i2c_recover();
		}
	}
}


/*
static void ADC_Configuration(void)
{
	int i,j;
	//int i,j,temp2;

	adc_config_t adcConfigStruct;
	adc_conv_seq_config_t adcConvSeqConfigStruct;

	adcConfigStruct.clockMode = kADC_ClockSynchronousMode; // Using sync clock source.
	adcConfigStruct.clockDividerNumber = ADC_CLOCK_DIVIDER;
	adcConfigStruct.enableLowPowerMode = false;
	adcConfigStruct.voltageRange = kADC_HighVoltageRange;//kADC_LowVoltageRange,  kADC_HighVoltageRange

	ADC_Init(ADC_BASE, &adcConfigStruct);

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	ADC_EnableConvSeqA(ADC_BASE, false);

	//	adcConvSeqConfigStruct.channelMask = ((1 << ADC_SAMPLE_CHANNEL_NUMBER5) |(1 << ADC_SAMPLE_CHANNEL_NUMBER8) | (1 <<ADC_SAMPLE_CHANNEL_NUMBER9));
	//	adcConvSeqConfigStruct.channelMask = ((1 << ADC_SAMPLE_CHANNEL_NUMBER9) |(1 << ADC_SAMPLE_CHANNEL_NUMBER8) | (1 <<ADC_SAMPLE_CHANNEL_NUMBER5));

	//	adcConvSeqConfigStruct.channelMask =  (1 <<ADC_SAMPLE_CHANNEL_NUMBER5) ;

	//adcConvSeqConfigStruct.channelMask = 800;


	//	temp2 = ((1<<5) | (1<<8) | (1<<9));
	//	adcConvSeqConfigStruct.channelMask = temp2;

	adcConvSeqConfigStruct.channelMask = (1 <<ADC_SAMPLE_CHANNEL_NUMBER9);

	//	adcConvSeqConfigStruct.channelMask = ((1 << ADC_SAMPLE_CHANNEL_NUMBER5) |(1 << ADC_SAMPLE_CHANNEL_NUMBER8) | (1 <<ADC_SAMPLE_CHANNEL_NUMBER9));

	adcConvSeqConfigStruct.triggerMask = 0U;
	//	adcConvSeqConfigStruct.triggerPolarity = kADC_TriggerPolarityPositiveEdge;
	//	adcConvSeqConfigStruct.enableSingleStep = false;
	//	adcConvSeqConfigStruct.enableSyncBypass = false;
	//	adcConvSeqConfigStruct.interruptMode = kADC_InterruptForEachSequence;

	ADC_SetConvSeqAConfig(ADC_BASE, &adcConvSeqConfigStruct);
	ADC_EnableConvSeqA(ADC_BASE, true); // Enable the conversion sequence A.

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	// Clear the result register.

	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER5, &adcResultInfoStruct))
	{
	}
	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);


	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER8, &adcResultInfoStruct))
	{
	}
	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);


	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER9, &adcResultInfoStruct))
	{
	}
	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);

}
 */

/*
static void ADC_Configuration1(void){
	int i,j;

	adc_config_t adcConfigStruct;
	adc_conv_seq_config_t adcConvSeqConfigStruct;

	adcConfigStruct.clockMode = kADC_ClockSynchronousMode; // Using sync clock source.
	adcConfigStruct.clockDividerNumber = ADC_CLOCK_DIVIDER;
	adcConfigStruct.enableLowPowerMode = false;
	adcConfigStruct.voltageRange = kADC_HighVoltageRange;//kADC_LowVoltageRange,  kADC_HighVoltageRange

	ADC_Init(ADC_BASE, &adcConfigStruct);

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	ADC_EnableConvSeqA(ADC_BASE, false);
	//temp2 = ((1<<5) | (1<<8) | (1<<9));

	adcConvSeqConfigStruct.channelMask = (1 << ADC_SAMPLE_CHANNEL_NUMBER5);

	adcConvSeqConfigStruct.triggerMask = 0U;
	ADC_SetConvSeqAConfig(ADC_BASE, &adcConvSeqConfigStruct);
	ADC_EnableConvSeqA(ADC_BASE, true); // Enable the conversion sequence A.

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

}
 */

static void ADC_Configuration2(void){
	int i,j;

	adc_config_t adcConfigStruct;
	adc_conv_seq_config_t adcConvSeqConfigStruct;

	adcConfigStruct.clockMode = kADC_ClockSynchronousMode; /* Using sync clock source. */
	adcConfigStruct.clockDividerNumber = ADC_CLOCK_DIVIDER;
	adcConfigStruct.enableLowPowerMode = false;
	adcConfigStruct.voltageRange = kADC_HighVoltageRange;//kADC_LowVoltageRange,  kADC_HighVoltageRange

	ADC_Init(ADC_BASE, &adcConfigStruct);

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	ADC_EnableConvSeqA(ADC_BASE, false);
	//temp2 = ((1<<5) | (1<<8) | (1<<9));

	adcConvSeqConfigStruct.channelMask = (1 << ADC_SAMPLE_CHANNEL_NUMBER8);

	adcConvSeqConfigStruct.triggerMask = 0U;
	ADC_SetConvSeqAConfig(ADC_BASE, &adcConvSeqConfigStruct);
	ADC_EnableConvSeqA(ADC_BASE, true); /* Enable the conversion sequence A. */

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

}

static void ADC_Configuration3(void){
	int i,j;

	adc_config_t adcConfigStruct;
	adc_conv_seq_config_t adcConvSeqConfigStruct;

	adcConfigStruct.clockMode = kADC_ClockSynchronousMode; /* Using sync clock source. */
	adcConfigStruct.clockDividerNumber = ADC_CLOCK_DIVIDER;
	adcConfigStruct.enableLowPowerMode = false;
	adcConfigStruct.voltageRange = kADC_HighVoltageRange;//kADC_LowVoltageRange,  kADC_HighVoltageRange

	ADC_Init(ADC_BASE, &adcConfigStruct);

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	ADC_EnableConvSeqA(ADC_BASE, false);
	//temp2 = ((1<<5) | (1<<8) | (1<<9));

	adcConvSeqConfigStruct.channelMask = (1 << ADC_SAMPLE_CHANNEL_NUMBER9);

	adcConvSeqConfigStruct.triggerMask = 0U;
	ADC_SetConvSeqAConfig(ADC_BASE, &adcConvSeqConfigStruct);
	ADC_EnableConvSeqA(ADC_BASE, true); /* Enable the conversion sequence A. */

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

}

/*
void read_adc1_values(void){

//	float solar;
	int i,j;

	ADC_Configuration1();
	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER5, &adcResultInfoStruct))
	{
	}
	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	solar_adc = adcResultInfoStruct.result;
	//r1=620k r2=100k r2/(r1+r2)
	solar = (((float)(solar_adc) * 3.3/4095)/0.138);



//	PRINTF("ADC Value 5 = %04d\r\n", solar_adc);
//	PRINTF("Solar voltage = %02d.%02d \r\n", ((int)solar * 100)/100, (int)(solar * 100) % 100);

	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

}
 */

void read_adc3_values(void){

	//	float bat1;
	int i,j;

	ADC_Configuration3();
	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);


	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER9, &adcResultInfoStruct))
	{
	}
	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);
	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	bat1_adc = adcResultInfoStruct.result;
	//r1=620k r2=100k r2/(r1+r2)
	/*	bat1 = (((float)(bat1_adc) * 3.3/4095)/0.138);



	PRINTF("ADC Value 9 = %04d\r\n", bat1_adc);
	PRINTF("Bat1 Voltage = %02d.%02d \r\n", ((int)bat1 * 100)/100, (int)(bat1 * 100) % 100);

	 */


}


void read_adc2_values(void){

	//	float bat2, wind_direction;
	int i,j;

	ADC_Configuration2();
	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER8, &adcResultInfoStruct))
	{
	}
	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);
	for(i=0;i<100;i++)
		for(j=0;j<100;j++);

	//bat2_adc = adcResultInfoStruct.result;
	present_wd = adcResultInfoStruct.result;


	//r1=620k r2=100k r2/(r1+r2)
	//	bat2 = (((float)(bat2_adc) * 3.3/4095)/0.138);


	//	wind_direction = ((int)(present_wd * 0.088)) % 360;		// 360/4095 = 0.088
	//	PRINTF("ADC Value 8 = %04d\r\n", present_wd);
	//	PRINTF("Wind Direction = %02d.%02d \r\n", ((int)wind_direction * 100)/100, (int)(wind_direction * 100) % 100);

}

void ADC_ClockPower_Configuration(void){

	uint32_t frequency;

	/* Attach FRO clock to ADC0. */
	CLOCK_Select(kADC_Clk_From_Fro);
	CLOCK_SetClkDivider(kCLOCK_DivAdcClk, 1U);
	/* Power on ADC0. */
	POWER_DisablePD(kPDRUNCFG_PD_ADC0);

	frequency = CLOCK_GetFreq(ADC_CLOCK_SOURCE) / CLOCK_GetClkDivider(kCLOCK_DivAdcClk);

	ADC_DoSelfCalibration(ADC_BASE, frequency);

}


/*

void read_adc1_values(void){

	float solar;
	int i,j;

	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER5, &adcResultInfoStruct))
	{
	}
	//	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	solar_adc = adcResultInfoStruct.result;
	//r1=620k r2=100k r2/(r1+r2)
	solar = (((float)(solar_adc) * 3.3/4095)/0.138);


	PRINTF("ADC Value 5 = %04d\r\n", solar_adc);
	PRINTF("Solar voltage = %02d.%02d \r\n", ((int)solar * 100)/100, (int)(solar * 100) % 100);



	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

}


void read_adc2_values(void){

	float bat2;
	int i,j;

	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER8, &adcResultInfoStruct))
	{
	}
	//	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	bat2_adc = adcResultInfoStruct.result;
	//r1=620k r2=100k r2/(r1+r2)
	bat2 = (((float)(bat2_adc) * 3.3/4095)/0.138);


	PRINTF("ADC Value 8 = %04d\r\n", bat2_adc);
	PRINTF("bat2 volt = %02d.%02d \r\n", ((int)bat2 * 100)/100, (int)(bat2 * 100) % 100);



	for(i=0;i<100;i++)
		for(j=0;j<2000;j++);

}




void read_adc3_values(void){

	int i,j;

	ADC_DoSoftwareTriggerConvSeqA(ADC_BASE);
	while (!ADC_GetChannelConversionResult(ADC_BASE, ADC_SAMPLE_CHANNEL_NUMBER9, &adcResultInfoStruct))
	{
	}
	//	ADC_GetConvSeqAGlobalConversionResult(ADC_BASE, &adcResultInfoStruct);
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	bat1_adc = adcResultInfoStruct.result;
	//r1=620k r2=100k r2/(r1+r2)
	//	bat1 = (((float)(bat1_adc) * 3.3/4095)/0.138);


	//	PRINTF("ADC Value 9 = %04d\r\n", bat1_adc);
	//	PRINTF("Bat1 Voltage = %02d.%02d \r\n", ((int)bat1 * 100)/100, (int)(bat1 * 100) % 100);



	for(i=0;i<100;i++)
		for(j=0;j<500;j++);

}

 */






/*
void get_status(){
	int i,j;
	for (i=0; i<9; i++)
		i2c_clkval[i] = 0;

	int status;

	float wd;

	char wd_cmd[6]; //={0x02,0x90,0x00};

	wd_cmd[0] = 0x0B;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<1000;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);


	status = i2c_clkval1[0] & 0b00111000;

	wd_cmd[0] = 0x05;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<1000;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[0];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	wd_cmd[1] = 0x06;

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &wd_cmd[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Write;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<1000;i++)
		for(j=0;j<200;j++);

	XITC_I2C_TH.slaveAddress = WD_ADDR;
	XITC_I2C_TH.flags = 0;
	XITC_I2C_TH.data = &i2c_clkval1[1];
	XITC_I2C_TH.dataSize = 1;
	XITC_I2C_TH.direction = kI2C_Read;
	I2C_MasterTransferBlocking(I2C_MASTER1, &XITC_I2C_TH);

	for(i=0;i<100;i++)
		for(j=0;j<200;j++);

	wd = ((i2c_clkval1[0]<<8) | (i2c_clkval1[1]));
//	wd	= ((i2c_clkval1[0])*256) + (i2c_clkval1[1]);


//	  int ang_hi = _getRegister(_RAWANGLEAddressMSB);
//	  int ang_lo = _getRegister(_RAWANGLEAddressLSB);

//	wd  = i2c_clkval1[0] * 22.5 + i2c_clkval1[1] * 0.087890625;
//	wd = wd * 0.087;

//	wd = (int) wd;

//	PRINTF("WD = %d\r\n", wd);

//	PRINTF("Wind Direction = %03d.%02d \r\n", ((int)wd * 1000)/1000, (int)(wd * 1000) % 1000);

	for(i=0;i<5000;i++)
		for(j=0;j<1000;j++);

}

 */


void init_counter_ws(void){
	// Enable clocks to peripherals
	SYSCON->SYSAHBCLKCTRL0 |= (SWM|SCT);

	SWM_SetMovablePinSelect(SWM0, kSWM_SCT_PIN0, kSWM_PortPin_P0_19);

	INPUTMUX->SCT_INMUX[0] = 0x0;

	// Configure the SCT ...
	// Give the module a reset
	SYSCON->PRESETCTRL0 &= (SCT0_RST_N);
	SYSCON->PRESETCTRL0 |= ~(SCT0_RST_N);


	SCT0->CONFIG |= (0<<UNIFY) | (Input<<CLKMODE) | (In0re<<CKSEL);

	SCT0->CTRL |= (0<<Stop_L) | (1<<Halt_L) | (1<<CLRCTR_L) | (0<<BIDIR_L) | (0<<PRE_L);

	SCT0->CTRL &= ~(1<<Halt_L);

}



void read_pulse_counts_in_1sec(void){

	//int pulse;
	/////////////////////
	//pulse_count = 0;
	// Avg_windspeed



	//	Global_Data.avg_ws = ((float)(ws_tot / 20)) / time_gone;
	//	Global_Data.avg_ws = Global_Data.avg_ws + ((float)ws_cf/10);

	// inst wind speed
	//	Global_Data.inst_ws = ((float)inst_ws) / 20;
	present_ws_sec_cnt++;


	// v1.14: the debounced count (wind_sample_1ms), taken and cleared as one step
	__disable_irq();
	inst_ws = s_wind_pulses;
	s_wind_pulses = 0;
	__enable_irq();

	//	printf("Number of pulses in the last second = %d \r\n", inst_ws);
	//printf("Number of pulses in the last second1 = %d\n\n\r", pulse_count);


	present_avg_ws += inst_ws;

	//	printf("Number of pulses in the last 15 min = %d \r\n", present_avg_ws);

	//	inst_ws1 = (float)inst_ws /20 ;

	//	PRINTF("Wind Speed = %02d.%02d \r\n", ((int)inst_ws1 * 100)/100, (int)(inst_ws1 * 100) % 100);


	//	avg_ws1 = ((float)(present_avg_ws / 20)) / present_ws_sec_cnt;

	//	PRINTF("Avg. Wind Speed = %02d.%02d \r\n", ((int)avg_ws1 * 100)/100, (int)(avg_ws1 * 100) % 100);

	////////////////////
}


void USART1_IRQHandler(void)
{



	char c;
	/*	if(LPC845_UART1->INTENSET & kUSART_TxReady){
		if(*xmit_ptr1 != '\0'){
			LPC845_UART1->TXDAT = *xmit_ptr1;
			xmit_ptr1++;
		}

		else{
			LPC845_UART1->INTENCLR = kUSART_TxReady;
			timer0_ovf_2ms_tx_en = 0;
			pAck_xmit1 = 0;
		}
	}*/

	if(LPC845_UART1->STAT & kUSART_RxReady){
		c = LPC845_UART1->RXDAT;
		switch(uart_recv_state1){
		case WAITING_FOR_STX1:
			if(c == '$'){
				gc_recv_buf1[0] = '$';
				recv_cnt1 = 1;
				uart_recv_state1 = RECEIVING_CMD1;
			}
			break;
		case RECEIVING_CMD1:
			if(c == '$')
				recv_cnt1 = 1;
			else{
				gc_recv_buf1[recv_cnt1++] = c;
			}
			//if(c == '\n')
			if(c == ';'){

				pckt_recvd = 1;
				uart_recv_state1 = CMD_RECVD1;	//v1.16: held until the main loop has read it (it went on receiving over it)
				/*		sscanf(gc_recv_buf1,"$B%c,%04d,%04d%;",
						&solar_status,
						&sc_bat1,
						&sc_bat2);
				uart_recv_state1 = WAITING_FOR_STX1;*/
				//uart_recv_state1 = CMD_RECVD1;
			}
			if(recv_cnt1 >= (int)sizeof(gc_recv_buf1))	//v1.19: was RBUF_SIZE (120): noise or a long message wrote past the 32 bytes
				uart_recv_state1 = WAITING_FOR_STX1;
			break;
		case CMD_RECVD1:
			break;
		default:
			break;
		}
	}

}


int main(void)
{

	int i, j, k;
	static volatile int last_rec_min;		//static: the probe can set it back to test a repeated boundary
	char rec_data;
	char lpc845_ver;
	// uint32_t sctimerClock;

	//	BOARD_BootClockFRO30M();


	SystemCoreClockUpdate();
	SysTick_Config(SystemCoreClock / TICKRATE_HZ);

	tc0_2ms = TC0_MAX_2MS_UART;
	tc1_5ms = TC1_MAX_5MS_RF;
	tc2_1s  = TC2_MAX_1S;
	tc3_100ms = TC3_MAX_100MS;
	tc4_10s  = TC4_MAX_10S;


	timer0_ovf_2ms_tx_en = 1;
	timer1_ovf_5ms = 0;
	timer2_ovf_uart = 0;
	timer3_ovf_100ms = 0;
	timer4_ovf_10s = 0;

	ws_sec_cnt = 0;

	rfpin_oldstate = 1;
	rfpin_prevstate = 1;
	rfpin_newstate = 1;
	rfpin_debouncecnt = 0;
	rf_val = 0;
	calib_rf = 0;
	rf_local = 0;
	calib_mode = 0;

	gi_rf_15min = 0;
	gi_last_rec_15min_rf = 0;

	gi_cur_blk = 0;
	gi_get_rec = 0;
	gi_rec_1min_rf = 0;
	gi_rec_15min_rf = 0;
	gi_rec_blk_no = 0;
	gi_rec_blk_found = 0;
	cur_offset_1min = 0;
	cur_offset_15min = 0;
	last_rec_min = -1;
	calib_timeout_min = 0;
	user_intr = 0;
	time_since_reset_interval = 0;

	Present_Date_Time.century = 20;
	Last_Rec_Date_Time.century = 20;

	uart_recv_state = WAITING_FOR_STX;
	uart_recv_state1 = WAITING_FOR_STX1;

	/* Select the main clock as source clock of USART0. */
	CLOCK_Select(kUART0_Clk_From_MainClk);
	CLOCK_Select(kI2C0_Clk_From_MainClk);
	CLOCK_Select(kI2C1_Clk_From_MainClk);
	CLOCK_Select(kUART1_Clk_From_MainClk);


	Pin_init();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	Init_UART_I2C_ADC_Pins();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	/* Initialize USART with configuration. */
	USART0_Init();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	USART1_Init();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	ADC_ClockPower_Configuration();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	//	ADC_Configuration();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	I2C0_init();
	for(i=0;i<100;i++)
		for(j=0;j<1000;j++);

	init_ext_rtc();
	for(i=0;i<1000;i++)
		for(j=0;j<2000;j++);


	//Wind counter and temperature/humidity bus. Always on: this firmware serves TRG and TWS alike,
	//and the LPC1768 build uses what its profile needs. PIO0_19 feeds both the wind and rain counters.
	init_counter_ws();
	for(i=0;i<1000;i++)
		for(j=0;j<2000;j++);


	I2C1_init();
	for(i=0;i<1000;i++)
		for(j=0;j<2000;j++);


	//CTRL v1.13: read the sensor now, not 10 s from now, so a slot right after a restart has live
	//temperature and humidity (001903, 2026-11-12 16:34). No sensor (TRG) gives up at once (v1.10).
	read_th_val();
	for(i=0;i<1000;i++)
		for(j=0;j<2000;j++);
	//for DMC
	bat2_adc = 0;

	inst_ws = 0;
	avg_ws = 0;

	last_rec_temperature = 0;
	last_rec_humid = 0;
	last_rec_ws = 0;
	last_rec_ws_sec = 0;
	last_rec_wd = 0;
	inst_ws = 0;
	avg_ws = 0;
	ws_sec_cnt = 0;
	last_rf = 0;
	rain_day_tips = 0;
	rain_total_restored = 0;
	wake_key_low_cnt = 0;
	wake_key_pressed = 0;
	sleep_holdoff_100ms = 0;
	wake_reason = 'B';
	reset_status = SYSCON->SYSRSTSTAT;
	SYSCON->SYSRSTSTAT = reset_status;	//writing the bits back clears them for the next restart
	rain_keep_restore(reset_status);
	if(!clock_keep_restore(reset_status)){	//v1.11: software clock time, if the RTC was out
		//v1.12: no time until the RTC is seen moving; an RTC that had stopped holds an old time
		//however well it runs now, so only a set ($S) ends that
		s_time_unconfirmed = rtc_was_halted ? 2 : 1;
		Present_Date_Time.year = 0;
		time_unconfirmed_starts++;
	}
	pckt_recvd = 0;

	GPIO_PortClear(GPIO, LPC845_PORT, 1u << LPC1768_PWR_STDN);
	GPIO_PortClear(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);
	GPIO_PortClear(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN);

	lpc845_ver = LPC845_VERSION;
	solar_status = 'N';
	sc_bat1 = 0;
	sc_bat2 = 0;

	/*	Set_Date_Time.year = 20;
	Set_Date_Time.month = 12;
	Set_Date_Time.date = 2;
	Set_Date_Time.hour = 15;
	Set_Date_Time.minute = 21;

	Set_Time();
	 */

	/* Init output LED GPIO. */
	//	GPIO_PortInit(GPIO, LPC845_PORT);
	//	GPIO_PinInit(GPIO, LPC845_PORT, LED_PIN, &gpio_output_config);

	//	GPIO_PortToggle(GPIO, LED_PORT, 1u << LED_PIN);
	//GPIO_PortSet(GPIO_Type *base, uint32_t port, uint32_t mask);
	//GPIO_PortClear(GPIO_Type *base, uint32_t port, uint32_t mask)

	/*   sctimer_config_t sctimerInfo;
    sctimerClock = SCTIMER_CLK_FREQ;
    SCTIMER_GetDefaultConfig(&sctimerInfo);
    SCTIMER_Init(SCT0, &sctimerInfo);
	 */


	Get_Time();
	last_rec_min = Present_Date_Time.minute;

	stack_guard_init();
	fw845_app_init();


	for(i=0;i<2000;i++)
		for(j=0;j<2000;j++);


	while (1)
	{

		{	//CTRL v1.17: only with the 1 ms tick still running (see s_systick_ms)
			static uint32_t s_fed_at_ms;
			const uint32_t now_ms = s_systick_ms;
			if(now_ms != s_fed_at_ms){
				s_fed_at_ms = now_ms;
				fw845_app_feed_watchdog();
			}
		}

		//Only a wake-up key while the LPC1768 is powered down. While it is running, COL2 also
		//goes low on its normal keypad scan, which must not switch the rails.
		if(wake_key_pressed && (sleep_holdoff_100ms == 0) && GPIO_PinRead(GPIO, LPC845_PORT, LPC1768_PWR_STDN)){
			time_since_reset_interval = 0;
			wake_reason = 'K';
			GPIO_PortClear(GPIO, LPC845_PORT, 1u << LPC1768_PWR_STDN);//wake up LPC
			GPIO_PortClear(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);//wake up communication module
			GPIO_PortClear(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN);//wake up lcd
			//	GPIO_PortSet(GPIO, LPC845_PORT, 1u << UI_ROW_PIN);//high row pin

			row2_input_configuration();

		}


		if(pckt_recvd == 1){

			pckt_recvd = 0;
		/*	rf_local =	(UART_RECV_Buffer[2]-'0')*1000+
						(UART_RECV_Buffer[3]-'0')*100+
						(UART_RECV_Buffer[4]-'0')*10+
						(UART_RECV_Buffer[5]-'0');*/

			//$BN1111,2222;

		//	gc_recv_buf1[3] = solar_status;

			//v1.16: only a whole $B<s>,dddd,dddd; frame. sc_bat1 becomes the battery voltage in the
			//record when it is above 0, so noise on this input must never get that far.
			bool sc_ok = (gc_recv_buf1[1] == 'B') && (gc_recv_buf1[3] == ',') && (gc_recv_buf1[8] == ',') &&
					(gc_recv_buf1[13] == ';');
			for(k = 4; sc_ok && k <= 12; k++){
				if(k != 8 && (gc_recv_buf1[k] < '0' || gc_recv_buf1[k] > '9')){
					sc_ok = false;
				}
			}
			if(sc_ok){
			solar_status = gc_recv_buf1[2];
			sc_bat1 =	(gc_recv_buf1[4]-'0')*1000+
									(gc_recv_buf1[5]-'0')*100+
									(gc_recv_buf1[6]-'0')*10+
									(gc_recv_buf1[7]-'0');

			sc_bat2 =	(gc_recv_buf1[9]-'0')*1000+
									(gc_recv_buf1[10]-'0')*100+
									(gc_recv_buf1[11]-'0')*10+
									(gc_recv_buf1[12]-'0');
			}


		/*	sscanf(gc_recv_buf1,"$B%c,%04d,%04d%;",
					&solar_status,
					&sc_bat1,
					&sc_bat2);*/

			uart_recv_state1 = WAITING_FOR_STX1;

		}
		//get status of gprs & lcd
		//g -> GPRS_OFF		G->GPRS_ON
		//u -> USB_OFF		U->USB_ON

		gprs_power = ((GPIO_PinRead(GPIO, LPC845_PORT, SIM7600_PWR_STDN))?'g':'G');
		usb_power = ((GPIO_PinRead(GPIO, LPC845_PORT, LCD_PWR_STDN))?'u':'U');

		if(uart_recv_state == CMD_RECVD){
			decode_command();
		}


		if(timer3_ovf_100ms == 1){
			//Hang timer only runs while the LPC1768 is powered: asleep is the normal state
			if(GPIO_PinRead(GPIO, LPC845_PORT, LPC1768_PWR_STDN)){
				time_since_reset_interval = 0;
			}
			else{
				time_since_reset_interval += 100;
			}
			if(sleep_holdoff_100ms > 0){
				sleep_holdoff_100ms--;
			}
			Get_Time();
			rtc_watch_100ms();
			soft_clock_100ms();
			//Late slot wake. Anything else that powered the LPC1768 meanwhile (DSP key, safety wake)
			//runs the slot itself, so the pending wake is dropped.
			if(late_wake_pending){
				if(!GPIO_PinRead(GPIO, LPC845_PORT, LPC1768_PWR_STDN)){
					late_wake_pending = 0;
				}
				else if(++late_wake_ticks >= (uint16_t)(slot_wake_s * 10U)){
					late_wake_pending = 0;
					late_wakes++;
					time_since_reset_interval = 0;
					GPIO_PortSet(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN);	//unattended: LCD stays off
					wake_reason = 'S';
					GPIO_PortClear(GPIO, LPC845_PORT, 1u << LPC1768_PWR_STDN);
					GPIO_PortClear(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);
					row2_input_configuration();
				}
			}
			stack_guard_check();
			rain_keep_save();
			timer3_ovf_100ms = 0;
		}

		if(timer4_ovf_10s == 1){
			read_th_val();
			for(i=0;i<100;i++)
				for(j=0;j<200;j++);

			read_adc2_values();
			for(i=0;i<100;i++)
				for(j=0;j<200;j++);

			read_adc3_values();
			for(i=0;i<100;i++)
				for(j=0;j<200;j++);

			timer4_ovf_10s = 0;

		}


		if(last_rec_min != Present_Date_Time.minute){

			//
			if(((Present_Date_Time.minute % 15 ) == 0) && (slot_key_now() == last_closed_slot)){
				repeat_closes++;
			}
			else if((Present_Date_Time.minute % 15 ) == 0){

				last_closed_slot = slot_key_now();
				store_data();

				time_since_reset_interval = 0;

				//An LPC1768 that is off gets the late wake above (LCD stays off). One already
				//running (operator using it, or a slot still finishing) runs this slot itself:
				//its rails are kept on as before.
				if(GPIO_PinRead(GPIO, LPC845_PORT, LPC1768_PWR_STDN)){
					late_wake_pending = 1;
					late_wake_ticks = 0;
				}
				else{
					GPIO_PortClear(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);
					row2_input_configuration();
				}


				present_avg_ws = 0;
				present_ws_sec_cnt = 0;


			}

			last_rec_min = Present_Date_Time.minute;

		}

		//if more than 11 minutes no heartbeat from LPC1768, LPC845 forcefully cuts all power.
		//The next 15-minute slot or DSP key powers it back up.
		if(time_since_reset_interval > (11*60*1000)){

			time_since_reset_interval = 0;
			GPIO_PortSet(GPIO, LPC845_PORT, 1u << LPC1768_PWR_STDN);
			GPIO_PortSet(GPIO, LPC845_PORT, 1u << SIM7600_PWR_STDN);
			GPIO_PortSet(GPIO, LPC845_PORT, 1u << LCD_PWR_STDN);

			row2_output_configuration();

			avg_ws = 0;
			ws_sec_cnt = 0;

		}



		if(calib_mode){
			if(calib_timeout_min == Present_Date_Time.minute)
				calib_mode = 0;
		}


		if(timer2_ovf_uart == 1){		//1 sec loop

			//	read_pulse_counts_in_1sec();

			timer2_ovf_uart = 0;

			if(calib_mode == 1){

				wait_tx_idle();
				sprintf(gc_xmit_buf, "$C%02d%02d%02d%02d%02d%02d%02d,%04d,%04d,%04d;",
						Present_Date_Time.century,
						Present_Date_Time.year,
						Present_Date_Time.month,
						Present_Date_Time.date,
						Present_Date_Time.hour,
						Present_Date_Time.minute,
						Present_Date_Time.sec,
						calib_rf,
						bat1_adc,
						bat2_adc);

				xmit_ptr = gc_xmit_buf;
				LPC845_UART0->INTENSET = kUSART_TxReady;
				pAck_xmit = 1;

				for(i=0;i<200;i++)
					for(j=0;j<300;j++);
			}

			//	uint16_t last_rf;
			//	float last_rec_temperature, last_rec_humid, last_rec_ws, last_rec_wd, inst_ws;

			//sprintf(gc_xmit_buf, "$D%04d;", rf_val);
			wait_tx_idle();
			sprintf(gc_xmit_buf, "$D%02d%02d%02d%02d%02d%02d%02d,%02d%02d%02d%02d%02d%02d%02d,%04d,%04d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%c,%c,%c,%04d,%04d,%c,%d,%d,%c,%d,%d,%d;",
					Present_Date_Time.century,
					Present_Date_Time.year,
					Present_Date_Time.month,
					Present_Date_Time.date,
					Present_Date_Time.hour,
					Present_Date_Time.minute,
					Present_Date_Time.sec,
					Last_Rec_Date_Time.century,
					Last_Rec_Date_Time.year,
					Last_Rec_Date_Time.month,
					Last_Rec_Date_Time.date,
					Last_Rec_Date_Time.hour,
					Last_Rec_Date_Time.minute,
					Last_Rec_Date_Time.sec,
					last_rf,
					bat1_adc,
					last_rec_temperature,
					last_rec_humid,
					last_rec_ws,
					last_rec_wd,
					inst_ws,
					last_rec_ws_sec,
					present_temperature,
					present_humid,
					present_avg_ws,
					present_wd,
					present_ws_sec_cnt,
					gprs_power,
					usb_power,
					lpc845_ver,
					sc_bat1,
					sc_bat2,
					solar_status,
					(int)rain_day_tips,
					LPC845_FW_TYPE,
					wake_reason,
					//v1.11: the clock state rides in bits 8-9 of this field (0 RTC, 1 software clock
					//as the RTC is silent, 2 as it is stuck). The frame must keep exactly 27 commas:
					//every LPC1768 firmware drops a frame with any other count (frame_checksum_ok)
					(int)((reset_status & 0xFFU) | ((uint32_t)rtc_state << 8) | ((uint32_t)(slot_wake_s & 0x3FU) << 10)),
					(int)rf_val,	//Tips so far in this slot, for the LCD
					(int)rain_total_restored);

			//XOR of everything between '$' and ';', sent as a last field: the LPC1768 drops a frame
			//that doesn't match, as a lost byte could otherwise move digits between fields
			{
				int frame_len = (int)strlen(gc_xmit_buf);
				uint8_t frame_xor = 0;
				for(int k = 1; k < frame_len - 1; k++){
					frame_xor ^= (uint8_t)gc_xmit_buf[k];
				}
				sprintf(&gc_xmit_buf[frame_len - 1], ",%02X;", frame_xor);
			}

			xmit_ptr = gc_xmit_buf;
			LPC845_UART0->INTENSET = kUSART_TxReady;
			pAck_xmit = 1;

			for(i=0;i<200;i++)
				for(j=0;j<110;j++);
			//			PRINTF("%d:%d\r\n",Present_Date_Time.minute, Present_Date_Time.sec);
		}


		//gi_get_rec flag is enabled when request from LPC1768 for data
		//Getting recorded data from structure and send it to LPC1765
		if (gi_get_rec == 1){
			wait_tx_idle();
			gi_rec_blk_no = get_cur_blk();		//for getting the block_number

			if(gi_rec_blk_found == 1){

				rec_data = 'Y';

				cur_offset_1min = (Get_Data_For_Date_Time.hour*60 + Get_Data_For_Date_Time.minute);
				cur_offset_15min = (((Get_Data_For_Date_Time.hour*60 + Get_Data_For_Date_Time.minute)/REC_INTERVAL) + RAIN_INDEX_SHIFT) % LOG_INTERVAL_15MIN_RF;

				//		gi_rec_1min_rf = Day_Samples[gi_rec_blk_no].rf_1min[cur_offset_1min];
				gi_rec_15min_rf = Day_Samples[gi_rec_blk_no].rf_15min[cur_offset_15min];
				gi_rec_bat1_adc= Day_Samples[gi_rec_blk_no].bat_adc_15min[cur_offset_15min];
				//		gi_rec_bat2_adc= Day_Samples[gi_rec_blk_no].adc2_15min[cur_offset_15min];

				//Rain-day total up to and including this sample
				uint32_t rec_cum_tips = 0;
				for(i=0; i<=cur_offset_15min; i++){
					if(Day_Samples[gi_rec_blk_no].rf_15min[i] != 0xFFFF){
						rec_cum_tips += Day_Samples[gi_rec_blk_no].rf_15min[i];
					}
				}


				for(i=0; i<80;i++){
					gc_xmit_buf[i] = 0;
				}

				if(gi_rec_15min_rf != 0xFFFF){
					//sprintf(gc_xmit_buf, "$R%04d;", gi_rec_15min_rf);
					//sprintf(gc_xmit_buf, "$R%04d;", gi_rec_15min_rf);
					sprintf(gc_xmit_buf, "$G%c,%02d%02d%02d%02d%02d%02d%02d,%02d%02d%02d%02d%02d%02d%02d,%d,%d,%d,%d,%d,%d,%d,%d;",
							rec_data,
							Present_Date_Time.century,
							Present_Date_Time.year,
							Present_Date_Time.month,
							Present_Date_Time.date,
							Present_Date_Time.hour,
							Present_Date_Time.minute,
							Present_Date_Time.sec,
							Get_Data_For_Date_Time.century,
							Get_Data_For_Date_Time.year,
							Get_Data_For_Date_Time.month,
							Get_Data_For_Date_Time.date,
							Get_Data_For_Date_Time.hour,
							Get_Data_For_Date_Time.minute,
							Get_Data_For_Date_Time.sec,
							gi_rec_15min_rf,
							gi_rec_bat1_adc,
							(int)Day_Samples[gi_rec_blk_no].temperature[cur_offset_15min],
							(int)Day_Samples[gi_rec_blk_no].humidity[cur_offset_15min],
							(int)Day_Samples[gi_rec_blk_no].ws[cur_offset_15min],
							(int)Day_Samples[gi_rec_blk_no].wd[cur_offset_15min],
							(int)Day_Samples[gi_rec_blk_no].ws_sec[cur_offset_15min],
							(int)rec_cum_tips);

					xmit_ptr = gc_xmit_buf;
					LPC845_UART0->INTENSET = kUSART_TxReady;
					pAck_xmit = 1;

					for(i=0;i<500;i++)
						for(j=0;j<600;j++);
				}

				else if((gi_rec_blk_found != 1)  || (gi_rec_15min_rf == 0xFFFF)){

					rec_data = 'N';

					sprintf(gc_xmit_buf, "$G%c,%02d%02d%02d%02d%02d%02d%02d,%02d%02d%02d%02d%02d%02d%02d;",
							rec_data,
							Present_Date_Time.century,
							Present_Date_Time.year,
							Present_Date_Time.month,
							Present_Date_Time.date,
							Present_Date_Time.hour,
							Present_Date_Time.minute,
							Present_Date_Time.sec,
							Get_Data_For_Date_Time.century,
							Get_Data_For_Date_Time.year,
							Get_Data_For_Date_Time.month,
							Get_Data_For_Date_Time.date,
							Get_Data_For_Date_Time.hour,
							Get_Data_For_Date_Time.minute,
							Get_Data_For_Date_Time.sec);

					xmit_ptr = gc_xmit_buf;
					LPC845_UART0->INTENSET = kUSART_TxReady;
					pAck_xmit = 1;

					for(i=0;i<500;i++)
						for(j=0;j<600;j++);

				}

				for(i=0;i<500;i++)
					for(j=0;j<500;j++);
			}
			else{
				//This rain day is no longer held (or the LPC845 lost power)
				rec_data = 'N';

				sprintf(gc_xmit_buf, "$G%c,%02d%02d%02d%02d%02d%02d%02d,%02d%02d%02d%02d%02d%02d%02d;",
						rec_data,
						Present_Date_Time.century,
						Present_Date_Time.year,
						Present_Date_Time.month,
						Present_Date_Time.date,
						Present_Date_Time.hour,
						Present_Date_Time.minute,
						Present_Date_Time.sec,
						Get_Data_For_Date_Time.century,
						Get_Data_For_Date_Time.year,
						Get_Data_For_Date_Time.month,
						Get_Data_For_Date_Time.date,
						Get_Data_For_Date_Time.hour,
						Get_Data_For_Date_Time.minute,
						Get_Data_For_Date_Time.sec);

				xmit_ptr = gc_xmit_buf;
				LPC845_UART0->INTENSET = kUSART_TxReady;
				pAck_xmit = 1;
			}

			gi_get_rec = 0;

		}

		/* CTRL v1.16: sleep until the next interrupt (the 1 ms tick at the latest). This chip is the
		 * only one powered all day and this loop used to spin flat out. Rain, wind, the wake key and
		 * all timing run in the tick interrupt and the UART in its own, so nothing waits on the loop
		 * for more than 1 ms; every clock keeps running in sleep (the watchdog too). */
		__WFI();

	}
}
