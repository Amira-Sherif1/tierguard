/*
 * tierguard.h  -  Tier Guard node firmware (STM32F401CCU6 ("Black Pill" type board))
 *
 * main.c needs only three additions (see the guide):
 *   USER CODE BEGIN Includes :  #include "tierguard.h"
 *   USER CODE BEGIN 2        :  TG_Init();
 *   USER CODE BEGIN 3        :  TG_Loop();
 *
 * Pin map (must match the CubeMX user labels):
 *   PA0  PULSE_IN    LM393 output, EXTI rising edge = one meter pulse
 *   PA1  ADC1_IN1    5 V rail sense (10k/10k divider) -> "mains present"
 *   PA4  ADC1_IN4    battery sense (100k/100k divider)
 *   PA9  USART1_TX   -> 1k -> NodeMCU D5 (GPIO14, SoftwareSerial RX)
 *   PA10 USART1_RX   <- NodeMCU D6 (GPIO12, SoftwareSerial TX)
 *   PB0  TEST_LED    red LED that fakes meter pulses for bench tests
 *   PB1  STATUS_LED  green LED, copies the comparator output (alignment aid)
 *   PB12 BTN_TEST    push button to GND (short press: 1000-pulse test, hold: LED solid)
 *   PB13 BTN_REPORT  push button to GND (send a report now)
 *   PC13 BOARD_LED   on-board LED, heartbeat (active low)
 */
#ifndef TIERGUARD_H
#define TIERGUARD_H

#include <stdint.h>

#define TG_FW_VERSION        "0.5.0-f401"

#define TG_DEFAULT_C         1000u   /* meter constant, imp/kWh (from the meter nameplate) */
#define TG_DEFAULT_INT_S     300u    /* report interval with mains present, seconds        */
#define TG_BATTERY_INT_S     900u    /* report interval on battery, seconds                */
#define TG_TICK_S            10u     /* RTC wake-up tick on battery (IWDG must be > this)  */
#define TG_DEBOUNCE_MS       100u     /* ignore a second edge closer than this               */
#define TG_BUF_N             128u    /* unacknowledged reports kept in RAM                  */
#define TG_MAINS_MV          4000u   /* 5 V rail above this = mains present                 */
#define TG_TEST_PULSES       1000u   /* pulses produced by one bench test                   */
#define TG_TEST_ON_MS        100u
#define TG_TEST_OFF_MS       400u
#define TG_CKPT_EVERY_S      (24u*3600u) /* flash checkpoint period (sector erase is slow)  */
#define TG_CKPT_ADDR         0x08020000u /* flash sector 5 (128 kB) of the 256 kB flash      */

/* flags carried in every report */
#define TG_F_ON_BATTERY      0x01u
#define TG_F_BOOT            0x02u
#define TG_F_WDG_RESET       0x04u
#define TG_F_BUF_OVERFLOW    0x08u
#define TG_F_TEST            0x10u
#define TG_F_RESTORED_FLASH  0x20u
#define TG_F_TIME_INVALID    0x40u

void TG_Init(void);
void TG_Loop(void);

#endif
