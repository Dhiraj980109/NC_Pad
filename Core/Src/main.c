/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Drone landing-pad charger controller
  *                   ADC voltage sense + polarity detection + relay routing
  *                   + NPB-1200-48 CAN charger control (FDCAN)
  ******************************************************************************
  * SEQUENCE OF OPERATION (see Sequence_Run / SeqState_t below for the
  * full state machine):
  *
  *   1. Drone lands on the pad. Battery voltage (ADC) and polarity
  *      (which pad is +, which is -) are continuously measured.
  *   2. If battery voltage is below BATTERY_CHARGE_THRESHOLD_V, and a
  *      drone is detected (polarity != NONE), the charge sequence starts.
  *   3. Voltage must stay below the threshold CONTINUOUSLY for
  *      VOLTAGE_VERIFY_TIME_MS (5 s) before proceeding; any excursion
  *      resets this timer. Polarity is also required to stay the SAME
  *      value throughout this window (a change is treated as the
  *      connection being disturbed, and also resets the timer).
  *   4. After verification, wait an additional RELAY_SETTLE_DELAY_MS
  *      (2 s) before energizing anything.
  *   5. Energize the relay pair matching the detected polarity
  *      (FORWARD -> Relay 1 & 4, REVERSE -> Relay 2 & 3).
  *   6. Confirm the charger is OFF, verify the NPB's automatic restart
  *      threshold/configuration, verify (and correct if necessary) CV/CC,
  *      then perform the documented "stop and start" procedure
  *      (NPB_SetOperation(false) -> confirm -> NPB_SetOperation(true)
  *      -> confirm) to begin charging.
  *
  *   Any failure at any step (voltage instability, polarity fault,
  *   CV/CC verification failure, charger start/stop not confirmed)
  *   aborts the attempt, de-energizes the relays, waits
  *   RETRY_DELAY_MS (12 s) and retries. After MAX_RETRY_ATTEMPTS (3)
  *   consecutive failures the controller LATCHES into a FAULT state:
  *   relays stay off and no further attempts are made until the pad
  *   goes empty (polarity == NONE) and a new landing is detected.
  *
  * TERMINAL
  *   Status is printed once per STATUS_PERIOD_MS while IDLE/monitoring.
  *   Press '1'/'2'/'3' for the manual NPB menu only while IDLE with the
  *   pad empty. Menu reads are blocking, so commands are ignored during
  *   any automatic sequence activity.
  *
  * WIRING
  *   ADC input (via 15k/1k divider)   -> PA0  (ADC1_IN1)
  *   Polarity sense FWD (opto U1 out) -> PB0
  *   Polarity sense REV (opto U2 out) -> PB1
  *   Relay 1 / 2 / 3 / 4               -> PA4 / PA5 / PA6 / PA8
  *   UART2 TX/RX                       -> PA2 / PA3 (ST-Link Virtual COM Port)
  *   UART1 TX/RX                       -> PC4 / PC5 (Arduino D1 / D0, Pi SU109)
  *   FDCAN1 TX/RX                      -> PA11 / PA12 (set in CubeMX .ioc)
  *
  * FILES REQUIRED IN THE PROJECT
  *   main.c (this file), npb_can.c, npb_can.h
  *   npb_menu.c is NOT used -- remove it from the build (duplicate symbols).
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "npb_can.h"
#include "../../Bootloader/ncbl_layout.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */
typedef enum {
    POLARITY_NONE = 0,   // both HIGH - no drone / no connection detected
    POLARITY_FORWARD,    // A -> B
    POLARITY_REVERSE,    // B -> A
    POLARITY_FAULT       // both LOW - unexpected/invalid electrical state
} Polarity_t;

typedef enum {
    SEQ_IDLE = 0,             // waiting for a drone with a low battery
    SEQ_VOLTAGE_VERIFY,       // voltage must stay low & polarity stable for 5s
    SEQ_SETTLE_DELAY,         // 2s wait after verification, before relays
    SEQ_RELAYS_ON,            // energize relay pair for detected polarity
    SEQ_VERIFY_CHARGE_PARAMS, // confirm/correct charger CV & CC
    SEQ_CHARGER_RESTART,      // stop/start the charger per its manual
    SEQ_CHARGING,             // charging in progress, monitoring NPB status
    SEQ_CHARGED_WAIT,         // NPB remains enabled and handles recharge threshold
    SEQ_RETRY_WAIT,           // delay before retrying after a failed attempt
    SEQ_FAULT_LATCHED,        // 3 failed attempts - latched until pad is empty
    SEQ_MANUAL_STOP           // operator stop - held until resumed or pad is empty
} SeqState_t;
/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
#define DIVIDER_RATIO   16.0f   // (R1 + R2) / R2 = (15k + 1k) / 1k
#define ADC_MAX         4095.0f
#define NUM_SAMPLES     16      // samples to average (max 32)
#define BATT_ADC_CHANNEL ADC_CHANNEL_1   // PA0

// VDDA is measured each cycle from VREFINT and its factory calibration.
// A result outside this window means the measurement itself is broken.
#define VDDA_MIN_V      2.9f
#define VDDA_MAX_V      3.6f

// Empirical calibration: actual = CAL_GAIN * measured + CAL_OFFSET
// NOTE: these were fitted when VDDA was assumed to be exactly 3.3 V.
// Re-fit them now that VDDA is measured from VREFINT.
#define CAL_GAIN        1.01522f
#define CAL_OFFSET      1.23612f

// Polarity detection inputs (PC817 outputs, LOW = that direction conducting)
#define POLARITY_FWD_PIN   GPIO_PIN_0
#define POLARITY_REV_PIN   GPIO_PIN_1
#define POLARITY_GPIO_PORT GPIOB

// Relay outputs (opto-isolated driver, GPIO HIGH = relay ON)
#define RELAY1_PIN      GPIO_PIN_4
#define RELAY2_PIN      GPIO_PIN_5
#define RELAY3_PIN      GPIO_PIN_6
#define RELAY4_PIN      GPIO_PIN_8
#define RELAY_GPIO_PORT GPIOA

#define STATUS_PERIOD_MS 500U
#define OUTPUT_CURRENT_POLL_INTERVAL_MS 2000U
#define MENU_INPUT_TIMEOUT_MS 30000U
#define CURVE_LINE_SIZE       80U

/* ---- Battery / pack parameters -------------------------------------- */
/* 12S Li-ion pack, absolute max 50.4 VDC.
 * BATTERY_CHARGE_THRESHOLD_V is a PLACEHOLDER (~3.7 V/cell nominal).
 * Set this to the real "needs charging" threshold for your pack before
 * production use. */
#define BATTERY_CHARGE_THRESHOLD_V   50.0f
#define BATTERY_MAX_VOLTAGE_V        50.4f

/* ---- Charger target CV/CC (placeholders - set to your real charge
 * profile before production use) and the tolerance used to decide
 * whether the charger's current settings are "close enough". ---------- */
#define DEFAULT_CHARGE_TARGET_CV_V 50.4f
#define DEFAULT_CHARGE_TARGET_CC_A 10.0f
#define CHARGE_CV_TOLERANCE_V  0.10f
#define CHARGE_CC_TOLERANCE_A  0.10f

/* ---- Sequence timing (per the specified operating procedure) -------- */
#define VOLTAGE_VERIFY_TIME_MS   5000U   // step 3: 5s continuous verification
#define RELAY_SETTLE_DELAY_MS    2000U   // step 4: 2s wait before energizing
#define RELAY_CONTACT_SETTLE_MS  200U    // brief settle after relay closure
#define OPERATION_CONFIRM_TIMEOUT_MS 2000U // stop/start read-back timeout
#define OPERATION_POLL_INTERVAL_MS   100U
#define CHARGE_STATUS_POLL_INTERVAL_MS 500U
#define CHARGE_STATUS_READ_TIMEOUT_MS  250U

/* ---- Retry / fault handling ------------------------------------------ */
#define MAX_RETRY_ATTEMPTS   3U
#define RETRY_DELAY_MS       12000U
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

ADC_HandleTypeDef hadc1;

FDCAN_HandleTypeDef hfdcan1;

UART_HandleTypeDef huart1;
UART_HandleTypeDef huart2;

/* USER CODE BEGIN PV */
volatile uint16_t readValue = 0;
volatile float adcVoltage = 0.0f;
volatile float voltage = 0.0f;
volatile float vddaVoltage = 0.0f;

static SeqState_t seqState = SEQ_IDLE;
static uint32_t   seqStateEnteredAt = 0;
static uint32_t   seqVerifyStartedAt = 0;
static Polarity_t seqVerifyPolarity = POLARITY_NONE;
static uint8_t     seqAttemptCount = 0;
static Polarity_t  seqActivePolarity = POLARITY_NONE; // polarity locked-in for the current attempt
/* Tracks whether the pad has been seen empty (polarity == NONE) since the
 * last attempt sequence started. Used to tell a genuinely NEW landing
 * apart from IDLE being re-entered between retries of the SAME landing,
 * so the retry counter is only reset on a real new landing. */
static bool         seqPadWasEmpty = true;
/* Guarded service relay selection. It is held only while the pad is empty;
   any detected input immediately cancels it and returns control to auto mode. */
static bool         manualRelayOverride = false;
static bool         chargerStatusValid = false;
static bool         chargerIsFull = false;
static uint32_t     lastChargeStatusReadAt = 0U;
static uint32_t     lastOutputCurrentReadAt = 0U;
static uint32_t     lastManualChargeStartAt = 0U;
static bool         manualChargeStartRequested = false;
/* The charger retains its curve profile. Use its read-back as the source of
 * truth at boot; service changes update these runtime targets immediately. */
static float        chargeTargetCvV = DEFAULT_CHARGE_TARGET_CV_V;
static float        chargeTargetCcA = DEFAULT_CHARGE_TARGET_CC_A;

/* 30 WS2812B LEDs in series on PA9. PA9 is unused by the current .ioc pin map.
 * Status colors: fault=yellow, charging=blinking green, charged=solid red. */
#define WS2812_GPIO_PORT GPIOA
#define WS2812_PIN       GPIO_PIN_9
#define WS2812_LED_COUNT 30U
#define WS2812_T0H_CYCLES 60U
#define WS2812_T1H_CYCLES 120U
#define WS2812_BIT_CYCLES 210U
static uint32_t ws2812LastBlinkAt = 0U;
static bool ws2812BlinkOn = false;
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MX_GPIO_Init(void);
static void MX_ADC1_Init(void);
static void MX_FDCAN1_Init(void);
static void MX_USART1_UART_Init(void);
static void MX_USART2_UART_Init(void);
/* USER CODE BEGIN PFP */
static bool ADC_SelectChannel(uint32_t channel);
static uint16_t Read_ADC_Averaged(uint32_t channel, uint8_t numSamples);
static Polarity_t Read_Polarity(void);
static const char* Polarity_ToString(Polarity_t p);
static void Set_Relays(Polarity_t polarity);
static void Relays_AllOff(void);
static void Measure(void);
static void printMenu(void);
static bool readLine(UART_HandleTypeDef *uart, char *buf, uint16_t maxLen);
static void Curve_Report(void);
static void Curve_Write(UART_HandleTypeDef *uart);
static void Menu_Poll(void);
static void Manual_ChargeStart(void);
static void Manual_ChargeStop(void);
static void Manual_ChargeResume(void);
static void Enter_Bootloader(UART_HandleTypeDef *uart);
static void WS2812_Init(void);
static void WS2812_SetColor(uint8_t red, uint8_t green, uint8_t blue);
static void WS2812_UpdateStatus(void);

static void Sequence_ToState(SeqState_t next, const char *reason);
static bool Sequence_ConfirmOperation(bool wantOn);
static void Sequence_Run(void);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/**
  * @brief  Sends printf output to both the ST-Link console and Pi UART.
  */
#ifdef __GNUC__
int _write(int file, char *ptr, int len)
{
    (void)HAL_UART_Transmit(&huart2, (uint8_t *)ptr, (uint16_t)len, HAL_MAX_DELAY);
    (void)HAL_UART_Transmit(&huart1, (uint8_t *)ptr, (uint16_t)len, HAL_MAX_DELAY);
    return len;
}
#endif

/* ------------------------------------------------------------------ */
/*  ADC                                                                */
/* ------------------------------------------------------------------ */

/**
  * @brief  Points ADC1's single regular conversion at the given channel.
  *         Selecting ADC_CHANNEL_VREFINT also enables the internal
  *         reference path (done inside HAL_ADC_ConfigChannel).
  */
static bool ADC_SelectChannel(uint32_t channel)
{
    ADC_ChannelConfTypeDef sConfig = {0};

    sConfig.Channel = channel;
    sConfig.Rank = ADC_REGULAR_RANK_1;
    sConfig.SamplingTime = ADC_SAMPLETIME_640CYCLES_5; // >= 4 us needed for VREFINT
    sConfig.SingleDiff = ADC_SINGLE_ENDED;
    sConfig.OffsetNumber = ADC_OFFSET_NONE;
    sConfig.Offset = 0;

    return (HAL_ADC_ConfigChannel(&hadc1, &sConfig) == HAL_OK);
}

/**
  * @brief  Reads the given ADC channel several times and returns a trimmed
  *         mean (lowest 25% and highest 25% discarded to reject spikes).
  */
static uint16_t Read_ADC_Averaged(uint32_t channel, uint8_t numSamples)
{
    uint16_t samples[32];
    uint32_t sum = 0;

    if (numSamples > 32) numSamples = 32;
    if (numSamples < 4) numSamples = 4;

    if (!ADC_SelectChannel(channel))
        return UINT16_MAX;

    for (uint8_t i = 0; i < numSamples; i++)
    {
        if (HAL_ADC_Start(&hadc1) != HAL_OK)
            return UINT16_MAX;

        if (HAL_ADC_PollForConversion(&hadc1, 1000) != HAL_OK)
        {
            HAL_ADC_Stop(&hadc1);
            return UINT16_MAX;
        }
        samples[i] = HAL_ADC_GetValue(&hadc1);
        if (HAL_ADC_Stop(&hadc1) != HAL_OK)
        {
            return UINT16_MAX;
        }
    }

    // bubble sort (fine for <= 32 samples)
    for (uint8_t i = 0; i < numSamples - 1; i++)
    {
        for (uint8_t j = 0; j < numSamples - i - 1; j++)
        {
            if (samples[j] > samples[j + 1])
            {
                uint16_t tmp = samples[j];
                samples[j] = samples[j + 1];
                samples[j + 1] = tmp;
            }
        }
    }

    uint8_t trim = numSamples / 4;
    uint8_t count = 0;
    for (uint8_t i = trim; i < numSamples - trim; i++)
    {
        sum += samples[i];
        count++;
    }

    return (uint16_t)(sum / count);
}

/* ------------------------------------------------------------------ */
/*  Polarity + relays                                                  */
/* ------------------------------------------------------------------ */

static Polarity_t Read_Polarity(void)
{
    // Opto pulls the line LOW when conducting
    bool fwdActive = (HAL_GPIO_ReadPin(POLARITY_GPIO_PORT, POLARITY_FWD_PIN) == GPIO_PIN_RESET);
    bool revActive = (HAL_GPIO_ReadPin(POLARITY_GPIO_PORT, POLARITY_REV_PIN) == GPIO_PIN_RESET);

    if (fwdActive && !revActive)  return POLARITY_FORWARD;
    if (revActive && !fwdActive)  return POLARITY_REVERSE;
    if (!fwdActive && !revActive) return POLARITY_NONE;

    return POLARITY_FAULT; // both active at once - unexpected
}

static const char* Polarity_ToString(Polarity_t p)
{
    switch (p)
    {
        case POLARITY_FORWARD: return "FORWARD (A->B)";
        case POLARITY_REVERSE: return "REVERSE (B->A)";
        case POLARITY_NONE:    return "NONE";
        case POLARITY_FAULT:   return "FAULT";
        default:               return "UNKNOWN";
    }
}

static const char* Seq_ToString(SeqState_t s)
{
    switch (s)
    {
        case SEQ_IDLE:                  return "IDLE";
        case SEQ_VOLTAGE_VERIFY:        return "VOLTAGE_VERIFY";
        case SEQ_SETTLE_DELAY:          return "SETTLE_DELAY";
        case SEQ_RELAYS_ON:             return "RELAYS_ON";
        case SEQ_VERIFY_CHARGE_PARAMS:  return "VERIFY_CHARGE_PARAMS";
        case SEQ_CHARGER_RESTART:       return "CHARGER_RESTART";
        case SEQ_CHARGING:              return "CHARGING";
        case SEQ_CHARGED_WAIT:          return "CHARGED_WAIT";
        case SEQ_RETRY_WAIT:            return "RETRY_WAIT";
        case SEQ_FAULT_LATCHED:         return "FAULT_LATCHED";
        case SEQ_MANUAL_STOP:           return "MANUAL_STOP";
        default:                        return "UNKNOWN";
    }
}

/**
  * @brief  FORWARD -> Relay 1 & 4 ON, REVERSE -> Relay 2 & 3 ON,
  *         NONE / FAULT -> all OFF.
  */
static void Set_Relays(Polarity_t polarity)
{
    GPIO_PinState r1 = GPIO_PIN_RESET;
    GPIO_PinState r2 = GPIO_PIN_RESET;
    GPIO_PinState r3 = GPIO_PIN_RESET;
    GPIO_PinState r4 = GPIO_PIN_RESET;

    switch (polarity)
    {
        case POLARITY_FORWARD:
            r1 = GPIO_PIN_SET;
            r4 = GPIO_PIN_SET;
            break;

        case POLARITY_REVERSE:
            r2 = GPIO_PIN_SET;
            r3 = GPIO_PIN_SET;
            break;

        case POLARITY_NONE:
        case POLARITY_FAULT:
        default:
            break; // all stay OFF
    }

    HAL_GPIO_WritePin(RELAY_GPIO_PORT, RELAY1_PIN, r1);
    HAL_GPIO_WritePin(RELAY_GPIO_PORT, RELAY2_PIN, r2);
    HAL_GPIO_WritePin(RELAY_GPIO_PORT, RELAY3_PIN, r3);
    HAL_GPIO_WritePin(RELAY_GPIO_PORT, RELAY4_PIN, r4);
}

static void Relays_AllOff(void)
{
    Set_Relays(POLARITY_NONE);
}

/* ------------------------------------------------------------------ */
/* WS2812B status pixel                                                */
/* ------------------------------------------------------------------ */

static inline void WS2812_WaitCycles(uint32_t start, uint32_t cycles)
{
    while ((uint32_t)(DWT->CYCCNT - start) < cycles) { }
}

static void WS2812_Init(void)
{
    GPIO_InitTypeDef init = {0};
    __HAL_RCC_GPIOA_CLK_ENABLE();
    HAL_GPIO_WritePin(WS2812_GPIO_PORT, WS2812_PIN, GPIO_PIN_RESET);
    init.Pin = WS2812_PIN;
    init.Mode = GPIO_MODE_OUTPUT_PP;
    init.Pull = GPIO_NOPULL;
    init.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    HAL_GPIO_Init(WS2812_GPIO_PORT, &init);

    /* DWT provides cycle-level edge timing without tying up a timer/DMA. */
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static void WS2812_WriteByte(uint8_t value)
{
    for (uint8_t mask = 0x80U; mask != 0U; mask >>= 1U)
    {
        uint32_t bitStart = DWT->CYCCNT;
        WS2812_GPIO_PORT->BSRR = WS2812_PIN;
        uint32_t highCycles = ((value & mask) != 0U) ? WS2812_T1H_CYCLES : WS2812_T0H_CYCLES;
        WS2812_WaitCycles(bitStart, highCycles);
        WS2812_GPIO_PORT->BSRR = (uint32_t)WS2812_PIN << 16U;
        WS2812_WaitCycles(bitStart, WS2812_BIT_CYCLES);
    }
}

static void WS2812_SetColor(uint8_t red, uint8_t green, uint8_t blue)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    for (uint32_t led = 0U; led < WS2812_LED_COUNT; ++led)
    {
        WS2812_WriteByte(green); /* WS2812B byte order is GRB. */
        WS2812_WriteByte(red);
        WS2812_WriteByte(blue);
    }
    uint32_t resetStart = DWT->CYCCNT;
    WS2812_WaitCycles(resetStart, HAL_RCC_GetHCLKFreq() / 10000U); /* >80 us reset/latch */
    if (primask == 0U) __enable_irq();
}

static void WS2812_UpdateStatus(void)
{
    static SeqState_t lastState = (SeqState_t)-1;
    static bool lastBlinkOn = false;
    static bool lastFaultActive = false;
    uint32_t now = HAL_GetTick();
    uint8_t red = 0U, green = 0U, blue = 0U;
    bool faultActive = (seqState == SEQ_FAULT_LATCHED) ||
                       (seqState == SEQ_RETRY_WAIT) ||
                       (Read_Polarity() == POLARITY_FAULT);

    if (faultActive)
    {
        red = 255U;
        green = 96U; /* yellow */
    }
    else if (seqState == SEQ_CHARGING)
    {
        if ((uint32_t)(now - ws2812LastBlinkAt) >= 500U)
        {
            ws2812LastBlinkAt = now;
            ws2812BlinkOn = !ws2812BlinkOn;
        }
        if (ws2812BlinkOn) green = 255U;
    }
    else if (seqState == SEQ_CHARGED_WAIT)
    {
        red = 255U;
    }
    else if (seqState == SEQ_IDLE)
    {
        red = 80U;
        blue = 160U; /* purple while waiting in IDLE */
    }
    else if (seqState == SEQ_MANUAL_STOP)
    {
        blue = 255U; /* blue while held by an operator stop */
    }
    else
    {
        ws2812BlinkOn = false;
    }

    bool blinkChanged = (seqState == SEQ_CHARGING) && (lastBlinkOn != ws2812BlinkOn);
    if (seqState != lastState || faultActive != lastFaultActive || blinkChanged)
    {
        WS2812_SetColor(red, green, blue);
        lastState = seqState;
        lastFaultActive = faultActive;
        lastBlinkOn = ws2812BlinkOn;
    }
}

/**
  * @brief  Takes one voltage + polarity measurement and updates the
  *         module-level readValue / adcVoltage / voltage globals.
  *         Does NOT touch the relays or the sequence state - the
  *         sequencer decides what to do with the measurement.
  */
static void Measure(void)
{
    /* Measure the real VDDA (the ADC's reference) from VREFINT and its
       factory calibration value, instead of assuming exactly 3.3 V. */
    uint16_t vrefintRaw = Read_ADC_Averaged(ADC_CHANNEL_VREFINT, NUM_SAMPLES);
    if ((vrefintRaw == UINT16_MAX) || (vrefintRaw == 0U))
    {
        vddaVoltage = 0.0f;
    }
    else
    {
        vddaVoltage = (float)__LL_ADC_CALC_VREFANALOG_VOLTAGE(vrefintRaw, LL_ADC_RESOLUTION_12B) / 1000.0f;
    }

    readValue = Read_ADC_Averaged(BATT_ADC_CHANNEL, NUM_SAMPLES);
    if ((readValue == UINT16_MAX) || (vddaVoltage < VDDA_MIN_V) || (vddaVoltage > VDDA_MAX_V))
    {
        /* Fail closed: invalid sensing must never look like a low battery. */
        adcVoltage = 0.0f;
        voltage = BATTERY_MAX_VOLTAGE_V + 1.0f;
        return;
    }
    adcVoltage = ((float)readValue / ADC_MAX) * vddaVoltage;
    voltage    = (CAL_GAIN * (adcVoltage * DIVIDER_RATIO)) + CAL_OFFSET;
}

/* ------------------------------------------------------------------ */
/*  Charging sequence state machine                                    */
/* ------------------------------------------------------------------ */

static void Sequence_ToState(SeqState_t next, const char *reason)
{
    printf("[SEQ] %s -> %s (%s)\r\n",
           Seq_ToString(seqState), Seq_ToString(next), reason);
    seqState = next;
    seqStateEnteredAt = HAL_GetTick();
}

/**
  * @brief  Writes the requested operation state to the NPB and polls
  *         NPB_GetOperation until it confirms the change or times out.
  * @retval true if the charger confirmed the requested state.
  */
static bool Sequence_ConfirmOperation(bool wantOn)
{
    if (!NPB_SetOperation(wantOn))
    {
        printf("[SEQ] NPB_SetOperation(%s) write failed\r\n", wantOn ? "ON" : "OFF");
        return false;
    }

    uint32_t start = HAL_GetTick();
    while ((HAL_GetTick() - start) < OPERATION_CONFIRM_TIMEOUT_MS)
    {
        bool isOn = false;
        if (NPB_GetOperation(&isOn, 500U) && (isOn == wantOn))
        {
            printf("[SEQ] Charger operation confirmed: %s\r\n", wantOn ? "ON" : "OFF");
            return true;
        }
        HAL_Delay(OPERATION_POLL_INTERVAL_MS);
    }

    printf("[SEQ] Charger operation NOT confirmed within %lu ms (wanted %s)\r\n",
           (unsigned long)OPERATION_CONFIRM_TIMEOUT_MS, wantOn ? "ON" : "OFF");
    return false;
}

/**
 * @brief  Aborts the current attempt, disconnects the battery, and
 *         moves to RETRY_WAIT or FAULT_LATCHED.
  */
static void Sequence_Abort(const char *reason)
{
    Relays_AllOff();
    seqAttemptCount++;

    printf("[SEQ] Attempt %u/%u FAILED: %s\r\n",
           seqAttemptCount, MAX_RETRY_ATTEMPTS, reason);

    if (seqAttemptCount >= MAX_RETRY_ATTEMPTS)
    {
        Sequence_ToState(SEQ_FAULT_LATCHED, "max retry attempts reached");
    }
    else
    {
        Sequence_ToState(SEQ_RETRY_WAIT, reason);
    }
}

/**
  * @brief  One call per STATUS_PERIOD_MS tick. Runs the charging
  *         sequence state machine. This function owns the relays;
  *         guarded service relay commands may also call it while IDLE/pad-empty.
  */
static void Sequence_Run(void)
{
    Polarity_t polarity = Read_Polarity();
    uint32_t nowInState = HAL_GetTick() - seqStateEnteredAt;

    switch (seqState)
    {
        case SEQ_IDLE:
        {
            if (manualRelayOverride)
            {
                if (polarity != POLARITY_NONE)
                {
                    Relays_AllOff();
                    manualRelayOverride = false;
                    printf("[MANUAL] Pad input detected; relays OFF, automatic control resumed\r\n");
                }
                else
                {
                    break; // hold service selection; suppress automatic landing start
                }
            }
            if (polarity == POLARITY_FAULT)
            {
                // Not a valid connection state; stay IDLE, relays already off.
                break;
            }
            if (polarity == POLARITY_NONE)
            {
                seqPadWasEmpty = true; // remember the pad was empty
                break; // no drone present
            }
            if (voltage >= BATTERY_CHARGE_THRESHOLD_V)
            {
                break; // drone present, but battery does not need charging
            }

            // Drone detected with a low battery: start verification.
            // Only reset the retry counter if this is a genuinely NEW
            // landing (pad was empty since the last attempt) - a retry
            // that cycles back through IDLE must NOT reset the count,
            // otherwise the fault latch after MAX_RETRY_ATTEMPTS can
            // never be reached.
            if (seqPadWasEmpty)
            {
                seqAttemptCount = 0;
            }
            seqPadWasEmpty = false;
            seqVerifyPolarity = polarity;
            seqVerifyStartedAt = HAL_GetTick();
            Sequence_ToState(SEQ_VOLTAGE_VERIFY, "drone detected, battery below threshold");
            break;
        }

        case SEQ_VOLTAGE_VERIFY:
        {
            if (polarity == POLARITY_NONE || polarity == POLARITY_FAULT)
            {
                Sequence_ToState(SEQ_IDLE, "drone/connection lost during verification");
                break;
            }
            if (polarity != seqVerifyPolarity)
            {
                // Orientation changed mid-verification - restart the timer.
                seqVerifyPolarity = polarity;
                seqVerifyStartedAt = HAL_GetTick();
                printf("[SEQ] Polarity changed during verification, timer reset\r\n");
                break;
            }
            if (voltage >= BATTERY_CHARGE_THRESHOLD_V)
            {
                // Voltage came back up above threshold - restart the timer.
                seqVerifyStartedAt = HAL_GetTick();
                printf("[SEQ] Voltage rose above threshold during verification, timer reset\r\n");
                break;
            }

            if ((HAL_GetTick() - seqVerifyStartedAt) >= VOLTAGE_VERIFY_TIME_MS)
            {
                seqActivePolarity = polarity;
                Sequence_ToState(SEQ_SETTLE_DELAY, "voltage + polarity verified for 5s");
            }
            break;
        }

        case SEQ_SETTLE_DELAY:
        {
            if (polarity == POLARITY_NONE || polarity == POLARITY_FAULT
                || polarity != seqActivePolarity || voltage >= BATTERY_CHARGE_THRESHOLD_V)
            {
                Sequence_ToState(SEQ_IDLE, "connection changed during settle delay");
                break;
            }

            if (nowInState >= RELAY_SETTLE_DELAY_MS)
            {
                Sequence_ToState(SEQ_RELAYS_ON, "settle delay complete");
            }
            break;
        }

        case SEQ_RELAYS_ON:
        {
            Set_Relays(seqActivePolarity);
            printf("[SEQ] Relays energized for %s\r\n", Polarity_ToString(seqActivePolarity));
            HAL_Delay(RELAY_CONTACT_SETTLE_MS);
            Sequence_ToState(SEQ_VERIFY_CHARGE_PARAMS, "relays closed");
            break;
        }

        case SEQ_VERIFY_CHARGE_PARAMS:
        {
            /* Curve parameters only take effect while remote operation is OFF. */
            if (!Sequence_ConfirmOperation(false))
            {
                Sequence_Abort("charger must be confirmed OFF before profile configuration");
                break;
            }
            /* Refresh the charger-retained profile before verification so a
               prior dashboard setting is never replaced by the old 10 A default. */
            float storedCv = 0.0f, storedCc = 0.0f;
            if (!NPB_ReadChargingSettings(&storedCv, &storedCc) ||
                storedCv < 42.0f || storedCv > 80.0f ||
                storedCc < 0.0f || storedCc > 18.0f)
            {
                Sequence_Abort("could not read valid stored charger CV/CC; refusing to apply defaults");
                break;
            }
            chargeTargetCvV = storedCv;
            chargeTargetCcA = storedCc;
            if (NPB_EnsureFullRestart(BATTERY_CHARGE_THRESHOLD_V) &&
                NPB_EnsureChargingSettings(chargeTargetCvV, chargeTargetCcA,
                                            CHARGE_CV_TOLERANCE_V, CHARGE_CC_TOLERANCE_A))
            {
                /* CAN transactions block; recheck both sensors immediately
                   before allowing the charger to start. */
                Measure();
                polarity = Read_Polarity();
                if (voltage >= BATTERY_MAX_VOLTAGE_V ||
                    polarity == POLARITY_NONE || polarity == POLARITY_FAULT ||
                    polarity != seqActivePolarity)
                {
                    Sequence_Abort("pack voltage or connection became unsafe during profile check");
                    break;
                }
                Sequence_ToState(SEQ_CHARGER_RESTART, "CV/CC verified");
            }
            else
            {
                Sequence_Abort("CV/CC verification failed");
            }
            break;
        }

        case SEQ_CHARGER_RESTART:
        {
            // Documented procedure: stop, confirm, then start, confirm.
            if (!Sequence_ConfirmOperation(false))
            {
                Sequence_Abort("charger stop not confirmed");
                break;
            }
            if (!Sequence_ConfirmOperation(true))
            {
                Sequence_Abort("charger start not confirmed");
                break;
            }
            /* The operation confirmation loop blocks. Re-sample before
               declaring a successful start in case the pad changed then. */
            Measure();
            polarity = Read_Polarity();
            if (polarity == POLARITY_NONE || polarity == POLARITY_FAULT ||
                polarity != seqActivePolarity)
            {
                Relays_AllOff();
                Sequence_ConfirmOperation(false);
                Sequence_Abort("connection became unsafe during charger start");
                break;
            }
            Sequence_ToState(SEQ_CHARGING, "charger stop/start confirmed");
            chargerStatusValid = false;
            chargerIsFull = false;
            lastChargeStatusReadAt = HAL_GetTick() - CHARGE_STATUS_POLL_INTERVAL_MS;
            break;
        }

        case SEQ_CHARGING:
        {
            /* Charge completion is determined by the NPB FULLM flag, not the
               ADC voltage. The configured CV target may equal pack maximum. */
            if ((HAL_GetTick() - lastChargeStatusReadAt) >= CHARGE_STATUS_POLL_INTERVAL_MS)
            {
                uint16_t chargeStatus = 0U;
                lastChargeStatusReadAt = HAL_GetTick();
                if (NPB_GetChargeStatus(&chargeStatus, CHARGE_STATUS_READ_TIMEOUT_MS))
                {
                    chargerStatusValid = true;
                    chargerIsFull = ((chargeStatus & NPB_CHG_STATUS_FULL_MASK) != 0U);
                    printf("[NPB] Charger status: %s (CHG_STATUS=0x%04X)\r\n",
                           chargerIsFull ? "FULL" : "NOT_FULL", chargeStatus);

                    if (chargerIsFull)
                    {
                        /* Keep remote operation and relay path enabled. The
                           NPB's CHG_RST_VBAT/RSTE feature restarts charging
                           autonomously after the pack falls below threshold. */
                        Sequence_ToState(SEQ_CHARGED_WAIT,
                                         "charger FULL; waiting for NPB automatic restart");
                        break;
                    }
                }
                else
                {
                    chargerStatusValid = false;
                    printf("[NPB] Charge status read failed; continuing charger polling and connection checks\r\n");
                }
            }

            // Safety: if the drone lifts off or the connection becomes
            // invalid, stop charging immediately.
            if (polarity == POLARITY_NONE || polarity == POLARITY_FAULT
                || polarity != seqActivePolarity)
            {
                printf("[SEQ] Drone/connection changed while charging - stopping\r\n");
                Relays_AllOff();
                Sequence_ConfirmOperation(false);
                Sequence_ToState(SEQ_IDLE, "drone removed / connection changed");
            }
            break;
        }

        case SEQ_CHARGED_WAIT:
        {
            /* The charger and relay path stay enabled. NPB restarts the charge
               curve itself once CHG_RST_VBAT is crossed; wait for FULLM to
               clear instead of issuing another stop/start sequence. */
            if (polarity == POLARITY_NONE || polarity == POLARITY_FAULT ||
                polarity != seqActivePolarity)
            {
                Relays_AllOff();
                Sequence_ConfirmOperation(false);
                chargerStatusValid = false;
                chargerIsFull = false;
                seqPadWasEmpty = (polarity == POLARITY_NONE);
                Sequence_ToState(SEQ_IDLE, "charged drone removed or connection changed");
                break;
            }

            if ((HAL_GetTick() - lastChargeStatusReadAt) >= CHARGE_STATUS_POLL_INTERVAL_MS)
            {
                uint16_t chargeStatus = 0U;
                lastChargeStatusReadAt = HAL_GetTick();
                if (NPB_GetChargeStatus(&chargeStatus, CHARGE_STATUS_READ_TIMEOUT_MS))
                {
                    chargerStatusValid = true;
                    chargerIsFull = ((chargeStatus & NPB_CHG_STATUS_FULL_MASK) != 0U);
                    printf("[NPB] Charger status: %s (CHG_STATUS=0x%04X)\r\n",
                           chargerIsFull ? "FULL" : "NOT_FULL", chargeStatus);
                    if (!chargerIsFull)
                    {
                        Sequence_ToState(SEQ_CHARGING,
                                         "NPB automatic restart detected; charging resumed");
                    }
                }
                else
                {
                    chargerStatusValid = false;
                    printf("[NPB] Charge status read failed while waiting for automatic restart\r\n");
                }
            }
            break;
        }

        case SEQ_RETRY_WAIT:
        {
            if (nowInState >= RETRY_DELAY_MS)
            {
                Sequence_ToState(SEQ_IDLE, "retry delay elapsed");
            }
            break;
        }

        case SEQ_FAULT_LATCHED:
        {
            Relays_AllOff(); // enforced every tick while latched
            if (polarity == POLARITY_NONE)
            {
                // Pad is empty - allow a fresh landing to clear the fault.
                seqAttemptCount = 0;
                seqPadWasEmpty = true;
                Sequence_ToState(SEQ_IDLE, "pad empty, fault cleared");
            }
            break;
        }

        case SEQ_MANUAL_STOP:
        {
            /* IDLE would restart a low pack on its own, so hold here until
               the operator resumes or the drone is removed. */
            Relays_AllOff(); // enforced every tick while stopped
            if (polarity == POLARITY_NONE)
            {
                seqAttemptCount = 0;
                seqPadWasEmpty = true;
                Sequence_ToState(SEQ_IDLE, "pad empty, manual stop cleared");
            }
            break;
        }

        default:
            Sequence_ToState(SEQ_IDLE, "unknown state, resetting");
            break;
    }
}

/* ------------------------------------------------------------------ */
/*  NPB serial menu (manual/service use)                               */
/* ------------------------------------------------------------------ */

static void printMenu(void)
{
    printf("\r\n");
    printf("======================================\r\n");
    printf("       NPB-1200-48 CONTROLLER\r\n");
    printf("======================================\r\n");
    printf("1 - Set Voltage (manual)\r\n");
    printf("2 - Set Current (manual)\r\n");
    printf("3 - Read Settings\r\n");
    printf("C - Read complete charge curve and charger identity\r\n");
    printf("W - Write complete charge curve (dashboard line format)\r\n");
    printf("4 - Release manual relay control (all OFF)\r\n");
    printf("5 - Manual relay FORWARD (R1+R4)\r\n");
    printf("6 - Manual relay REVERSE (R2+R3)\r\n");
    printf("7 - Manually restart charger (CHARGED_WAIT only)\r\n");
    printf("S - Stop charging and hold (relays open, charger OFF)\r\n");
    printf("R - Resume after a manual stop\r\n");
    printf("UPDATE - Restart into firmware update bootloader (pad empty)\r\n");
    printf("(automatic sequence runs continuously; status every %u ms)\r\n",
           (unsigned)STATUS_PERIOD_MS);
    printf("======================================\r\n");
}

/**
  * @brief  Blocking read of one line (until Enter) with local echo and
  *         backspace support.
  */
static bool readInput(UART_HandleTypeDef *uart, char *buf, uint16_t maxLen, bool echo)
{
    uint16_t idx = 0;
    uint8_t c;
    uint32_t startedAt = HAL_GetTick();

    while (idx < maxLen - 1)
    {
        /* A manual stop holds the relays open and the charger OFF, so service
           input may continue with a drone on the pad in that state only. */
        if ((seqState != SEQ_MANUAL_STOP && Read_Polarity() != POLARITY_NONE) ||
            (HAL_GetTick() - startedAt) >= MENU_INPUT_TIMEOUT_MS)
        {
            printf("\r\nService input cancelled (pad occupied or timeout).\r\n");
            return false;
        }

        /* Short receive timeout keeps the pad detector responsive while
           waiting for the service operator to finish typing. */
        __HAL_UART_CLEAR_FLAG(uart, UART_CLEAR_OREF | UART_CLEAR_NEF | UART_CLEAR_FEF);
        if (HAL_UART_Receive(uart, &c, 1, 100U) != HAL_OK)
            continue;

        if (c == '\r' || c == '\n')
        {
            if (idx == 0)
                continue; // ignore leading CR/LF
            break;
        }

        if (echo && (c == 0x08 || c == 0x7F) && idx > 0) // backspace
        {
            idx--;
            HAL_UART_Transmit(uart, (uint8_t *)"\b \b", 3, HAL_MAX_DELAY);
            continue;
        }

        if (echo)
        {
            HAL_UART_Transmit(uart, &c, 1, HAL_MAX_DELAY); // local echo
        }
        buf[idx++] = (char)c;
    }

    buf[idx] = '\0';
    printf("\r\n");
    return true;
}

static bool readLine(UART_HandleTypeDef *uart, char *buf, uint16_t maxLen)
{
    return readInput(uart, buf, maxLen, true);
}

/**
  * @brief  Checks for a menu key without blocking the sequence loop.
  *         If a key arrives, the menu runs to completion (blocking)
  *         before returning. This is intended for commissioning/service
  *         use, not for interrupting an in-progress automatic charge
  *         cycle - avoid using it while SEQ_CHARGING is active.
  */
static void Manual_ChargeStart(void)
{
    uint32_t now = HAL_GetTick();
    Polarity_t polarity = Read_Polarity();

    if (seqState != SEQ_CHARGED_WAIT ||
        polarity == POLARITY_NONE || polarity == POLARITY_FAULT ||
        polarity != seqActivePolarity)
    {
        printf("[MANUAL] Charge start refused: requires CHARGED_WAIT and the same valid pad polarity\r\n");
        return;
    }
    if (manualChargeStartRequested &&
        (now - lastManualChargeStartAt) < 10000U)
    {
        printf("[MANUAL] Charge start refused: wait 10 seconds between restart attempts\r\n");
        return;
    }

    Measure();
    polarity = Read_Polarity();
    if (voltage >= BATTERY_MAX_VOLTAGE_V || polarity != seqActivePolarity)
    {
        printf("[MANUAL] Charge start refused: pack voltage or polarity is unsafe\r\n");
        return;
    }

    manualChargeStartRequested = true;
    lastManualChargeStartAt = now;
    printf("[MANUAL] Restarting NPB once (OFF then ON); FULLM may remain set if NPB still considers the pack full\r\n");
    if (!Sequence_ConfirmOperation(false))
    {
        printf("[MANUAL] Charge restart failed: charger OFF was not confirmed\r\n");
        return;
    }

    Measure();
    polarity = Read_Polarity();
    if (seqState != SEQ_CHARGED_WAIT || polarity != seqActivePolarity ||
        voltage >= BATTERY_MAX_VOLTAGE_V)
    {
        Relays_AllOff();
        Sequence_ToState(SEQ_IDLE, "manual charge start cancelled: pad changed or voltage unsafe");
        Sequence_ConfirmOperation(false);
        printf("[MANUAL] Charge start cancelled after safety recheck\r\n");
        return;
    }

    if (!Sequence_ConfirmOperation(true))
    {
        Relays_AllOff();
        Sequence_ToState(SEQ_IDLE, "manual charge start failed; relays opened");
        printf("[MANUAL] Charge restart failed: charger ON was not confirmed\r\n");
        return;
    }

    uint16_t chargeStatus = 0U;
    lastChargeStatusReadAt = HAL_GetTick();
    if (NPB_GetChargeStatus(&chargeStatus, CHARGE_STATUS_READ_TIMEOUT_MS))
    {
        chargerStatusValid = true;
        chargerIsFull = ((chargeStatus & NPB_CHG_STATUS_FULL_MASK) != 0U);
        printf("[MANUAL] Restart result: %s (CHG_STATUS=0x%04X)\r\n",
               chargerIsFull ? "still FULL" : "NOT_FULL / charging",
               chargeStatus);
        if (!chargerIsFull)
        {
            Sequence_ToState(SEQ_CHARGING, "manual charger restart confirmed by NOT_FULL status");
        }
    }
    else
    {
        chargerStatusValid = false;
        printf("[MANUAL] Restart sent, but CHG_STATUS read failed; remaining in CHARGED_WAIT\r\n");
    }
}

/**
  * @brief  Operator stop from any active sequence state. The charger goes
  *         OFF first so the relays do not break charge current, and the
  *         relays open even if OFF is not confirmed. Holds in
  *         SEQ_MANUAL_STOP because IDLE would restart a low pack by itself.
  */
static void Manual_ChargeStop(void)
{
    if (seqState == SEQ_IDLE || seqState == SEQ_MANUAL_STOP || seqState == SEQ_FAULT_LATCHED)
    {
        printf("[MANUAL] Stop ignored: nothing to stop in %s\r\n", Seq_ToString(seqState));
        return;
    }

    bool chargerOff = Sequence_ConfirmOperation(false);
    if (chargerOff)
    {
        HAL_Delay(RELAY_CONTACT_SETTLE_MS); /* let the output current fall */
    }
    else
    {
        printf("[MANUAL] Charger OFF not confirmed; opening relays anyway\r\n");
    }
    Relays_AllOff();
    chargerStatusValid = false;
    chargerIsFull = false;
    manualChargeStartRequested = false;
    Sequence_ToState(SEQ_MANUAL_STOP, "operator stop; resume or clear the pad");
}

/**
  * @brief  Releases a manual stop. Returning to IDLE means a restart goes
  *         through the full verification sequence with a fresh retry count.
  */
static void Manual_ChargeResume(void)
{
    if (seqState != SEQ_MANUAL_STOP)
    {
        printf("[MANUAL] Resume ignored: not in MANUAL_STOP\r\n");
        return;
    }
    seqPadWasEmpty = true;
    Sequence_ToState(SEQ_IDLE, "operator resume; full start sequence applies");
}

/**
  * @brief  Prints the charger's complete curve and identity as one line each
  *         for the dashboard. The curve line comes last: it marks the report
  *         as finished, and identity reads may fail without affecting it.
  */
static void Curve_Report(void)
{
    NPB_Curve_t curve;
    NPB_Identity_t identity;
    uint16_t status = 0U;
    uint16_t restart = 0U;

    if (NPB_ReadIdentity(&identity))
    {
        printf("[NPB-ID] model=%s|mfr=%s|date=%s|serial=%s|rev=%02X%02X%02X%02X%02X%02X\r\n",
               identity.model, identity.manufacturer, identity.date, identity.serial,
               identity.revision[0], identity.revision[1], identity.revision[2],
               identity.revision[3], identity.revision[4], identity.revision[5]);
    }

    if (!NPB_ReadCurve(&curve) ||
        !NPB_GetChargeStatus(&status, CHARGE_STATUS_READ_TIMEOUT_MS) ||
        !NPB_ReadParameter(CMD_CHG_RST_VBAT, &restart, CHARGE_STATUS_READ_TIMEOUT_MS))
    {
        printf("[CURVE] READ FAIL\r\n");
        return;
    }

    printf("[CURVE] READ OK cc=%u tc=%u cv=%u fv=%u cct=%u cvt=%u fvt=%u cfg=%u status=%u restart=%u\r\n",
           curve.cc, curve.tc, curve.cv, curve.fv,
           curve.ccTimeout, curve.cvTimeout, curve.fvTimeout, curve.config, status, restart);
}

/**
  * @brief  SMBus CRC-8 (polynomial 0x07), the checksum the SBP-001 programmer
  *         puts on its serial frames. Here it stops a corrupted dashboard line
  *         from reaching the charger.
  */
static uint8_t Curve_Crc8(const char *text, size_t length)
{
    uint8_t crc = 0U;

    for (size_t i = 0U; i < length; i++)
    {
        crc ^= (uint8_t)text[i];
        for (uint8_t bit = 0U; bit < 8U; bit++)
        {
            crc = (uint8_t)((crc & 0x80U) ? ((crc << 1) ^ 0x07U) : (crc << 1));
        }
    }
    return crc;
}

/**
  * @brief  Parses "cc tc cv fv cct cvt fvt cfg*CRC": raw register values in
  *         decimal, then the CRC of everything before '*' in two hex digits.
  */
static bool Curve_ParseLine(const char *line, NPB_Curve_t *curve)
{
    const char *star = strchr(line, '*');
    uint16_t *fields[] = {
        &curve->cc, &curve->tc, &curve->cv, &curve->fv,
        &curve->ccTimeout, &curve->cvTimeout, &curve->fvTimeout, &curve->config,
    };
    const char *cursor = line;
    char *end = NULL;

    if (star == NULL || strlen(star) != 3U ||
        strtoul(star + 1, &end, 16) != Curve_Crc8(line, (size_t)(star - line)) || *end != '\0')
    {
        return false;
    }
    for (size_t i = 0U; i < sizeof(fields) / sizeof(fields[0]); i++)
    {
        unsigned long value = strtoul(cursor, &end, 10);
        if (end == cursor || value > 0xFFFFUL)
            return false;
        *fields[i] = (uint16_t)value;
        cursor = end;
    }
    return cursor == star;
}

/**
  * @brief  Dashboard curve write. Same gate as the CV/CC commands. The MCU
  *         re-validates the line, requires the expected charger model, and
  *         confirms the charger OFF before changing any register.
  */
static void Curve_Write(UART_HandleTypeDef *uart)
{
    char line[CURVE_LINE_SIZE];
    NPB_Curve_t curve;
    NPB_Identity_t identity;
    const char *problem;
    const char *failedStep = NULL;
    bool configChanged = false;

    if (!Sequence_ConfirmOperation(false))
    {
        printf("[CURVE] WRITE REFUSED charger OFF not confirmed\r\n");
        return;
    }

    printf("[CURVE] READY\r\n");
    /* No echo: the whole line arrives in one burst, and transmitting between
       received bytes would overrun the UART. */
    if (!readInput(uart, line, sizeof(line), false))
    {
        printf("[CURVE] WRITE REFUSED no input\r\n");
        return;
    }
    if (!Curve_ParseLine(line, &curve))
    {
        printf("[CURVE] WRITE REFUSED bad line or CRC\r\n");
        return;
    }
    problem = NPB_ValidateCurve(&curve);
    if (problem != NULL)
    {
        printf("[CURVE] WRITE REFUSED %s\r\n", problem);
        return;
    }
    if (!NPB_ReadIdentity(&identity) || strncmp(identity.model, "NPB-1200-48", 11U) != 0)
    {
        printf("[CURVE] WRITE REFUSED charger is not an NPB-1200-48\r\n");
        return;
    }
    /* Reads and input above block; recheck the gate before touching registers. */
    if (seqState != SEQ_MANUAL_STOP && (seqState != SEQ_IDLE || Read_Polarity() != POLARITY_NONE))
    {
        printf("[CURVE] WRITE REFUSED pad is no longer empty\r\n");
        return;
    }

    if (!NPB_WriteCurve(&curve, &configChanged, &failedStep))
    {
        printf("[CURVE] WRITE FAIL %s\r\n", failedStep);
        return;
    }

    chargeTargetCvV = (float)curve.cv / 100.0f;
    chargeTargetCcA = (float)curve.cc / 100.0f;
    printf("[CURVE] WRITE OK power_cycle=%u\r\n", configChanged ? 1U : 0U);
}

/**
  * @brief  Restarts into the UART bootloader for a firmware update. Called
  *         from the service menu with the pad empty and the sequence idle.
  *         The bootloader keeps relays and LEDs off and never starts CAN.
  */
static void Enter_Bootloader(UART_HandleTypeDef *uart)
{
    char line[16];

    /* 'U' was the menu key; the rest of "UPDATE" confirms it so line
       noise or a stray key cannot take the pad offline. */
    printf("[UPDATE] Type PDATE and Enter to confirm firmware update\r\n");
    if (!readLine(uart, line, sizeof(line)) || strcmp(line, "PDATE") != 0)
    {
        printf("[UPDATE] Cancelled\r\n");
        return;
    }

    Relays_AllOff();
    manualRelayOverride = false;
    if (!Sequence_ConfirmOperation(false))
    {
        printf("[UPDATE] Cancelled: charger OFF was not confirmed\r\n");
        return;
    }
    if (seqState != SEQ_IDLE || Read_Polarity() != POLARITY_NONE)
    {
        printf("[UPDATE] Cancelled: pad is no longer empty\r\n");
        return;
    }

    WS2812_SetColor(0U, 0U, 0U);
    printf("[UPDATE] Restarting into bootloader\r\n");
    HAL_Delay(20U);                                /* let the last bytes leave the UARTs */

    /* Backup registers survive the system reset; the bootloader clears it. */
    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_RCC_RTCAPB_CLK_ENABLE();
    SET_BIT(PWR->CR1, PWR_CR1_DBP);
    TAMP->BKP0R = NCBL_ENTER_MAGIC;
    NVIC_SystemReset();
}

static void Menu_Poll(void)
{
    uint8_t command;
    char line[32];
    UART_HandleTypeDef *commandUart = NULL;

    /* Bytes arriving faster than this loop polls set the overrun flag, and
       HAL's zero-timeout receive returns before it would clear it. While
       ORE is set the USART drops every new byte, so clear receive errors
       here or one burst would leave the UART deaf until reset. */
    __HAL_UART_CLEAR_FLAG(&huart1, UART_CLEAR_OREF | UART_CLEAR_NEF | UART_CLEAR_FEF);
    __HAL_UART_CLEAR_FLAG(&huart2, UART_CLEAR_OREF | UART_CLEAR_NEF | UART_CLEAR_FEF);

    if (HAL_UART_Receive(&huart2, &command, 1, 0) == HAL_OK)
    {
        commandUart = &huart2;
    }
    else if (HAL_UART_Receive(&huart1, &command, 1, 0) == HAL_OK)
    {
        commandUart = &huart1;
    }
    if (commandUart == NULL)
        return;

    /* This non-blocking command is accepted with a connected pack only via
       the guarded CHARGED_WAIT manual restart path. */
    if (command == '7')
    {
        Manual_ChargeStart();
        return;
    }

    /* Stop must work in every active state, including with a pack connected. */
    if (command == 'S')
    {
        Manual_ChargeStop();
        return;
    }
    if (command == 'R')
    {
        Manual_ChargeResume();
        return;
    }

    /* Other interactive service commands block, so only allow them with the
       pad empty and the automatic sequence idle. A manual stop also allows the
       CV/CC commands: relays are held open and the sequence cannot start. */
    bool padIdle = (seqState == SEQ_IDLE && Read_Polarity() == POLARITY_NONE);
    bool settingsCommand = (command == '1' || command == '2' || command == '3' ||
                            command == 'C' || command == 'W');
    if (!padIdle && !(seqState == SEQ_MANUAL_STOP && settingsCommand))
        return;

    switch (command)
    {
        case '1':
            if (!Sequence_ConfirmOperation(false)) { printf("Charger must be confirmed OFF first.\r\n"); break; }
            printf("\r\nEnter voltage in V (42-80), then Enter:\r\n");
            if (readLine(commandUart, line, sizeof(line)))
            {
                float requested = strtof(line, NULL);
                if (NPB_SetVoltage(requested))
                {
                    chargeTargetCvV = requested;
                    printf("[PROFILE] Charge voltage target saved: %.2f V\r\n", (double)chargeTargetCvV);
                }
            }
            printMenu();
            break;

        case '2':
            if (!Sequence_ConfirmOperation(false)) { printf("Charger must be confirmed OFF first.\r\n"); break; }
            printf("\r\nEnter current in A (0-18), then Enter:\r\n");
            if (readLine(commandUart, line, sizeof(line)))
            {
                float requested = strtof(line, NULL);
                if (NPB_SetCurrent(requested))
                {
                    chargeTargetCcA = requested;
                    printf("[PROFILE] Charge current target saved: %.2f A\r\n", (double)chargeTargetCcA);
                }
            }
            printMenu();
            break;

        case '3':
            if (!Sequence_ConfirmOperation(false)) { printf("Charger must be confirmed OFF first.\r\n"); break; }
            NPB_ReadSettings();
            printMenu();
            break;

        case 'C':
            Curve_Report();
            break;

        case 'W':
            Curve_Write(commandUart);
            Curve_Report();
            break;

        case 'U':
            Enter_Bootloader(commandUart);
            break;

        case '4':
            Relays_AllOff();
            manualRelayOverride = false;
            printf("[MANUAL] Relays OFF; automatic control resumed\r\n");
            break;

        case '5':
        case '6':
        {
            Polarity_t requested = (command == '5') ? POLARITY_FORWARD : POLARITY_REVERSE;
            if (!Sequence_ConfirmOperation(false))
            {
                printf("[MANUAL] Relay command refused: charger OFF was not confirmed\r\n");
                break;
            }
            /* Break before make, including when changing direction. */
            Relays_AllOff();
            HAL_Delay(100U);
            /* Recheck after the blocking charger confirmation/dead-time so a
               newly landed drone cannot be connected by a stale GUI command. */
            if (seqState != SEQ_IDLE || Read_Polarity() != POLARITY_NONE)
            {
                printf("[MANUAL] Relay command cancelled: pad is no longer empty\r\n");
                break;
            }
            Set_Relays(requested);
            manualRelayOverride = true;
            printf("[MANUAL] Relay selection applied: %s\r\n",
                   requested == POLARITY_FORWARD ? "FORWARD (R1+R4)" : "REVERSE (R2+R3)");
            break;
        }

        default:
            break; // ignore stray bytes (e.g. trailing CR/LF)
    }
}
/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{
  /* RCC reset flags survive a system reset. Capture them before HAL init and
     report after UART setup so a charger-start disturbance can be diagnosed. */
  uint32_t resetFlags = RCC->CSR;

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  WS2812_Init();
  MX_ADC1_Init();
  MX_FDCAN1_Init();
  MX_USART2_UART_Init();
  MX_USART1_UART_Init();
  /* USER CODE BEGIN 2 */

  printf("[BOOT] Reset flags: BOR=%u PIN=%u SW=%u IWDG=%u WWDG=%u OBL=%u LPWR=%u\r\n",
         (unsigned)((resetFlags & RCC_CSR_BORRSTF) != 0U),
         (unsigned)((resetFlags & RCC_CSR_PINRSTF) != 0U),
         (unsigned)((resetFlags & RCC_CSR_SFTRSTF) != 0U),
         (unsigned)((resetFlags & RCC_CSR_IWDGRSTF) != 0U),
         (unsigned)((resetFlags & RCC_CSR_WWDGRSTF) != 0U),
         (unsigned)((resetFlags & RCC_CSR_OBLRSTF) != 0U),
         (unsigned)((resetFlags & RCC_CSR_LPWRRSTF) != 0U));
  __HAL_RCC_CLEAR_RESET_FLAGS();

  /* Calibrate the ADC before first use */
  if (HAL_ADCEx_Calibration_Start(&hadc1, ADC_SINGLE_ENDED) != HAL_OK)
  {
    Error_Handler();
  }

  /* Start with relays OFF. Charger operation is controlled by the
     automatic sequence's documented stop/confirm then start/confirm step. */
  Relays_AllOff();

  printf("\r\n--- Drone Landing Pad Charger Controller ---\r\n");
  printf("Battery charge threshold: %.2f V (placeholder - confirm before production)\r\n",
         (double)BATTERY_CHARGE_THRESHOLD_V);
  NPB_CAN_Init(&hfdcan1);
  float bootCv = 0.0f, bootCc = 0.0f;
  if (NPB_ReadChargingSettings(&bootCv, &bootCc) &&
      bootCv >= 42.0f && bootCv <= 80.0f &&
      bootCc >= 0.0f && bootCc <= 18.0f)
  {
      chargeTargetCvV = bootCv;
      chargeTargetCcA = bootCc;
  }
  printf("Target charge profile: CV=%.2f V, CC=%.2f A\r\n",
         (double)chargeTargetCvV, (double)chargeTargetCcA);
  printMenu();

  seqState = SEQ_IDLE;
  seqStateEnteredAt = HAL_GetTick();

  uint32_t lastStatus = HAL_GetTick();
  /* USER CODE END 2 */

  /* Initialize led */
  BSP_LED_Init(LED_GREEN);

  /* Initialize USER push-button, will be used to trigger an interrupt each time it's pressed.*/
  BSP_PB_Init(BUTTON_USER, BUTTON_MODE_EXTI);

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
      /* Manual/service menu: if a key was pressed, it runs to completion. */
      Menu_Poll();

      /* Periodic measurement + sequence tick + status print */
      if ((HAL_GetTick() - lastStatus) >= STATUS_PERIOD_MS)
      {
          Measure();
          Sequence_Run();
          WS2812_UpdateStatus();

          /* READ_VOUT/READ_IOUT report hundredths of a volt/amp. Poll slowly
             during an active charge so the CAN transactions do not dominate
             the control loop, then forward engineering values to dashboards. */
          if ((seqState == SEQ_CHARGING || seqState == SEQ_CHARGED_WAIT) &&
              (HAL_GetTick() - lastOutputCurrentReadAt) >= OUTPUT_CURRENT_POLL_INTERVAL_MS)
          {
              uint16_t outputRaw = 0U;
              lastOutputCurrentReadAt = HAL_GetTick();
              if (NPB_ReadParameter(CMD_READ_VOUT, &outputRaw,
                                    CHARGE_STATUS_READ_TIMEOUT_MS))
              {
                  printf("Output Voltage: %.2f V\r\n",
                         (double)outputRaw / 100.0);
              }
              else
              {
                  printf("[NPB] Output voltage read failed\r\n");
              }
              if (NPB_ReadParameter(CMD_READ_IOUT, &outputRaw,
                                    CHARGE_STATUS_READ_TIMEOUT_MS))
              {
                  printf("Output Current: %.2f A\r\n",
                         (double)outputRaw / 100.0);
              }
              else
              {
                  printf("[NPB] Output current read failed\r\n");
              }
          }

          /* "Profile" is the CV/CC target the sequence writes to the charger
             before each charge; dashboards show it without a separate read. */
          printf("ADC raw: %4u | Voltage: %.3f V | PB0: %u PB1: %u | Polarity: %-16s | State: %s | Relays: R1=%u R2=%u R3=%u R4=%u | Relay mode: %s | Charger: %s | VDDA: %.3f V | Profile: CV=%.2f V CC=%.2f A\r\n",
                 readValue, (double)voltage,
                 (unsigned)(HAL_GPIO_ReadPin(POLARITY_GPIO_PORT, POLARITY_FWD_PIN) == GPIO_PIN_SET),
                 (unsigned)(HAL_GPIO_ReadPin(POLARITY_GPIO_PORT, POLARITY_REV_PIN) == GPIO_PIN_SET),
                 Polarity_ToString(Read_Polarity()), Seq_ToString(seqState),
                 (unsigned)((RELAY_GPIO_PORT->ODR & RELAY1_PIN) != 0U),
                 (unsigned)((RELAY_GPIO_PORT->ODR & RELAY2_PIN) != 0U),
                 (unsigned)((RELAY_GPIO_PORT->ODR & RELAY3_PIN) != 0U),
                 (unsigned)((RELAY_GPIO_PORT->ODR & RELAY4_PIN) != 0U),
                 manualRelayOverride ? "MANUAL" : "AUTO",
                 !chargerStatusValid ? "UNKNOWN" : (chargerIsFull ? "FULL" : "NOT_FULL"),
                 (double)vddaVoltage,
                 (double)chargeTargetCvV, (double)chargeTargetCcA);

          lastStatus = HAL_GetTick();
      }
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  HAL_PWREx_ControlVoltageScaling(PWR_REGULATOR_VOLTAGE_SCALE1_BOOST);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI;
  RCC_OscInitStruct.HSIState = RCC_HSI_ON;
  RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI;
  RCC_OscInitStruct.PLL.PLLM = RCC_PLLM_DIV4;
  RCC_OscInitStruct.PLL.PLLN = 85;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
  RCC_OscInitStruct.PLL.PLLQ = RCC_PLLQ_DIV2;
  RCC_OscInitStruct.PLL.PLLR = RCC_PLLR_DIV2;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV1;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_4) != HAL_OK)
  {
    Error_Handler();
  }
}

/**
  * @brief ADC1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_ADC1_Init(void)
{

  /* USER CODE BEGIN ADC1_Init 0 */

  /* USER CODE END ADC1_Init 0 */

  ADC_MultiModeTypeDef multimode = {0};
  ADC_ChannelConfTypeDef sConfig = {0};

  /* USER CODE BEGIN ADC1_Init 1 */

  /* USER CODE END ADC1_Init 1 */

  /** Common config
  */
  hadc1.Instance = ADC1;
  hadc1.Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4;
  hadc1.Init.Resolution = ADC_RESOLUTION_12B;
  hadc1.Init.DataAlign = ADC_DATAALIGN_RIGHT;
  hadc1.Init.GainCompensation = 0;
  hadc1.Init.ScanConvMode = ADC_SCAN_DISABLE;
  hadc1.Init.EOCSelection = ADC_EOC_SINGLE_CONV;
  hadc1.Init.LowPowerAutoWait = DISABLE;
  hadc1.Init.ContinuousConvMode = DISABLE;
  hadc1.Init.NbrOfConversion = 1;
  hadc1.Init.DiscontinuousConvMode = DISABLE;
  hadc1.Init.ExternalTrigConv = ADC_SOFTWARE_START;
  hadc1.Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
  hadc1.Init.DMAContinuousRequests = DISABLE;
  hadc1.Init.Overrun = ADC_OVR_DATA_PRESERVED;
  hadc1.Init.OversamplingMode = DISABLE;
  if (HAL_ADC_Init(&hadc1) != HAL_OK)
  {
    Error_Handler();
  }

  /** Configure the ADC multi-mode
  */
  multimode.Mode = ADC_MODE_INDEPENDENT;
  if (HAL_ADCEx_MultiModeConfigChannel(&hadc1, &multimode) != HAL_OK)
  {
    Error_Handler();
  }

  /** Configure Regular Channel
  */
  sConfig.Channel = ADC_CHANNEL_1;
  sConfig.Rank = ADC_REGULAR_RANK_1;
  sConfig.SamplingTime = ADC_SAMPLETIME_640CYCLES_5;
  sConfig.SingleDiff = ADC_SINGLE_ENDED;
  sConfig.OffsetNumber = ADC_OFFSET_NONE;
  sConfig.Offset = 0;
  if (HAL_ADC_ConfigChannel(&hadc1, &sConfig) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN ADC1_Init 2 */

  /* USER CODE END ADC1_Init 2 */

}

/**
  * @brief FDCAN1 Initialization Function
  * @param None
  * @retval None
  */
static void MX_FDCAN1_Init(void)
{

  /* USER CODE BEGIN FDCAN1_Init 0 */

  /* USER CODE END FDCAN1_Init 0 */

  /* USER CODE BEGIN FDCAN1_Init 1 */

  /* USER CODE END FDCAN1_Init 1 */
  hfdcan1.Instance = FDCAN1;
  hfdcan1.Init.ClockDivider = FDCAN_CLOCK_DIV1;
  hfdcan1.Init.FrameFormat = FDCAN_FRAME_CLASSIC;
  hfdcan1.Init.Mode = FDCAN_MODE_NORMAL;
  hfdcan1.Init.AutoRetransmission = DISABLE;
  hfdcan1.Init.TransmitPause = DISABLE;
  hfdcan1.Init.ProtocolException = DISABLE;
  hfdcan1.Init.NominalPrescaler = 17;
  hfdcan1.Init.NominalSyncJumpWidth = 1;
  hfdcan1.Init.NominalTimeSeg1 = 34;
  hfdcan1.Init.NominalTimeSeg2 = 5;
  hfdcan1.Init.DataPrescaler = 1;
  hfdcan1.Init.DataSyncJumpWidth = 1;
  hfdcan1.Init.DataTimeSeg1 = 1;
  hfdcan1.Init.DataTimeSeg2 = 1;
  hfdcan1.Init.StdFiltersNbr = 0;
  hfdcan1.Init.ExtFiltersNbr = 1;
  hfdcan1.Init.TxFifoQueueMode = FDCAN_TX_FIFO_OPERATION;
  if (HAL_FDCAN_Init(&hfdcan1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN FDCAN1_Init 2 */

  /* USER CODE END FDCAN1_Init 2 */

}

/**
  * @brief USART1 initialization for the Pi's SU109-TTL adapter on PC4/PC5.
  */
static void MX_USART1_UART_Init(void)
{
  huart1.Instance = USART1;
  huart1.Init.BaudRate = 115200;
  huart1.Init.WordLength = UART_WORDLENGTH_8B;
  huart1.Init.StopBits = UART_STOPBITS_1;
  huart1.Init.Parity = UART_PARITY_NONE;
  huart1.Init.Mode = UART_MODE_TX_RX;
  huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  huart1.Init.OverSampling = UART_OVERSAMPLING_16;
  huart1.Init.OneBitSampling = UART_ONE_BIT_SAMPLE_DISABLE;
  huart1.Init.ClockPrescaler = UART_PRESCALER_DIV1;
  huart1.AdvancedInit.AdvFeatureInit = UART_ADVFEATURE_NO_INIT;
  if (HAL_UART_Init(&huart1) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_UARTEx_SetTxFifoThreshold(&huart1, UART_TXFIFO_THRESHOLD_1_8) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_UARTEx_SetRxFifoThreshold(&huart1, UART_RXFIFO_THRESHOLD_1_8) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_UARTEx_DisableFifoMode(&huart1) != HAL_OK)
  {
    Error_Handler();
  }
}

/**
  * @brief USART2 Initialization Function
  * @param None
  * @retval None
  */
static void MX_USART2_UART_Init(void)
{

  /* USER CODE BEGIN USART2_Init 0 */

  /* USER CODE END USART2_Init 0 */

  /* USER CODE BEGIN USART2_Init 1 */

  /* USER CODE END USART2_Init 1 */
  huart2.Instance = USART2;
  huart2.Init.BaudRate = 115200;
  huart2.Init.WordLength = UART_WORDLENGTH_8B;
  huart2.Init.StopBits = UART_STOPBITS_1;
  huart2.Init.Parity = UART_PARITY_NONE;
  huart2.Init.Mode = UART_MODE_TX_RX;
  huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  huart2.Init.OverSampling = UART_OVERSAMPLING_16;
  huart2.Init.OneBitSampling = UART_ONE_BIT_SAMPLE_DISABLE;
  huart2.Init.ClockPrescaler = UART_PRESCALER_DIV1;
  huart2.AdvancedInit.AdvFeatureInit = UART_ADVFEATURE_NO_INIT;
  if (HAL_UART_Init(&huart2) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_UARTEx_SetTxFifoThreshold(&huart2, UART_TXFIFO_THRESHOLD_1_8) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_UARTEx_SetRxFifoThreshold(&huart2, UART_RXFIFO_THRESHOLD_1_8) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_UARTEx_DisableFifoMode(&huart2) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN USART2_Init 2 */

  /* USER CODE END USART2_Init 2 */

}

/**
  * @brief GPIO Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  /* USER CODE BEGIN MX_GPIO_Init_1 */

  /* USER CODE END MX_GPIO_Init_1 */

  /* GPIO Ports Clock Enable */
  __HAL_RCC_GPIOC_CLK_ENABLE();
  __HAL_RCC_GPIOF_CLK_ENABLE();
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(GPIOA, GPIO_PIN_4|GPIO_PIN_5|GPIO_PIN_6|GPIO_PIN_8, GPIO_PIN_RESET);

  /*Configure GPIO pins : PA4 PA5 PA6 PA8 */
  GPIO_InitStruct.Pin = GPIO_PIN_4|GPIO_PIN_5|GPIO_PIN_6|GPIO_PIN_8;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOA, &GPIO_InitStruct);

  /*Configure GPIO pins : PB0 PB1 */
  GPIO_InitStruct.Pin = GPIO_PIN_0|GPIO_PIN_1;
  GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
  GPIO_InitStruct.Pull = GPIO_PULLUP;
  HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);

  /* USER CODE BEGIN MX_GPIO_Init_2 */
  /* NOTE: PA2/PA3 (USART2), PC4/PC5 (USART1), PA0 (ADC), and FDCAN
     pins (PA11/PA12) are configured by the CubeMX-generated HAL_xxx_MspInit() functions, so
     they are NOT set up again here. Only the pins CubeMX does not know
     about are below. */

  /* Polarity detection inputs: PB0 (forward), PB1 (reverse).
     PC817 open-collector outputs need pull-ups. Enable MCU pull-ups as a
     fallback; retain the specified external 10k pull-ups for noise immunity. */
  GPIO_InitTypeDef GPIO_PolarityInit = {0};
  GPIO_PolarityInit.Pin = POLARITY_FWD_PIN | POLARITY_REV_PIN;
  GPIO_PolarityInit.Mode = GPIO_MODE_INPUT;
  GPIO_PolarityInit.Pull = GPIO_PULLUP;
  HAL_GPIO_Init(POLARITY_GPIO_PORT, &GPIO_PolarityInit);

  /* Relay outputs PA4, PA5, PA6, PA8: drive LOW (OFF) BEFORE switching the
     pins to output mode so the relays never glitch ON at start-up. */
  HAL_GPIO_WritePin(RELAY_GPIO_PORT,
                    RELAY1_PIN | RELAY2_PIN | RELAY3_PIN | RELAY4_PIN,
                    GPIO_PIN_RESET);

  GPIO_InitTypeDef GPIO_RelayInit = {0};
  GPIO_RelayInit.Pin = RELAY1_PIN | RELAY2_PIN | RELAY3_PIN | RELAY4_PIN;
  GPIO_RelayInit.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_RelayInit.Pull = GPIO_NOPULL;
  GPIO_RelayInit.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(RELAY_GPIO_PORT, &GPIO_RelayInit);
  /* USER CODE END MX_GPIO_Init_2 */
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state.
     Safety: force relays off before halting, so a HAL fault never leaves
     the battery connected to a charger in an unknown state. */
  Relays_AllOff();
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
