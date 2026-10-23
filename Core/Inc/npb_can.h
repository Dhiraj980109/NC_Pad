#ifndef NPB_CAN_H
#define NPB_CAN_H

#include "main.h"
#include <stdbool.h>
#include <stdint.h>

/*
 * NPB-1200-48 CAN IDs for address 0x03.
 * These match the working frames observed from the charger:
 *   RX from NPB: 0x000C0003
 *   TX to NPB : 0x000C0103
 */
#define NPB_ADDRESS  0x03U
#define NPB_TX_ID    (0x0C0100UL | NPB_ADDRESS)
#define NPB_RX_ID    (0x0C0000UL | NPB_ADDRESS)

/* NPB CAN commands */
#define CMD_OPERATION       0x0000U
#define CMD_VOUT_SET        0x0020U
#define CMD_IOUT_SET        0x0030U
#define CMD_FAULT_STATUS    0x0040U
#define CMD_READ_VOUT       0x0060U
#define CMD_READ_IOUT       0x0061U
#define CMD_CURVE_CC        0x00B0U
#define CMD_CURVE_CV        0x00B1U
#define CMD_CURVE_CONFIG    0x00B4U
#define CMD_CHG_STATUS      0x00B8U
#define CMD_CHG_RST_VBAT    0x00B9U
#define NPB_CHG_STATUS_FULL_MASK 0x0001U /* CHG_STATUS low-byte FULLM bit */
#define NPB_CURVE_CONFIG_CURVE_MODE_MASK 0x0080U /* CURVE_CONFIG low-byte CUVE */
#define NPB_CURVE_CONFIG_RESTART_ENABLE_MASK 0x0800U /* CURVE_CONFIG high-byte RSTE */

void NPB_CAN_Init(FDCAN_HandleTypeDef *hfdcan);

bool NPB_WriteParameter(uint16_t command, uint16_t value);
bool NPB_ReadParameter(uint16_t command, uint16_t *value, uint32_t timeout_ms);

bool NPB_SetOperation(bool on);
bool NPB_GetOperation(bool *on, uint32_t timeout_ms);
bool NPB_GetChargeStatus(uint16_t *status, uint32_t timeout_ms);
bool NPB_EnsureFullRestart(float restart_voltage);

bool NPB_SetVoltage(float voltage);
bool NPB_SetCurrent(float current);

bool NPB_VerifyChargingSettings(float expected_cv,
                                 float expected_cc,
                                 float cv_tolerance,
                                 float cc_tolerance);

bool NPB_EnsureChargingSettings(float expected_cv,
                                float expected_cc,
                                float cv_tolerance,
                                float cc_tolerance);

bool NPB_ReadChargingSettings(float *cv, float *cc);

void NPB_ReadSettings(void);
void NPB_PrintBusStatus(void);

#endif
