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
#define CMD_CURVE_FV        0x00B2U
#define CMD_CURVE_TC        0x00B3U
#define CMD_CURVE_CONFIG    0x00B4U
#define CMD_CURVE_CC_TIMEOUT 0x00B5U
#define CMD_CURVE_CV_TIMEOUT 0x00B6U
#define CMD_CURVE_FV_TIMEOUT 0x00B7U
#define CMD_CHG_STATUS      0x00B8U
#define CMD_CHG_RST_VBAT    0x00B9U
#define CMD_MFR_ID_B0B5     0x0080U
#define CMD_MFR_ID_B6B11    0x0081U
#define CMD_MFR_MODEL_B0B5  0x0082U
#define CMD_MFR_MODEL_B6B11 0x0083U
#define CMD_MFR_REVISION    0x0084U
#define CMD_MFR_DATE        0x0086U
#define CMD_MFR_SERIAL_B0B5 0x0087U
#define CMD_MFR_SERIAL_B6B11 0x0088U
#define NPB_CHG_STATUS_FULL_MASK 0x0001U /* CHG_STATUS low-byte FULLM bit */
#define NPB_CURVE_CONFIG_CURVE_MODE_MASK 0x0080U /* CURVE_CONFIG low-byte CUVE */
#define NPB_CURVE_CONFIG_RESTART_ENABLE_MASK 0x0800U /* CURVE_CONFIG high-byte RSTE */
#define NPB_CURVE_CONFIG_TWO_STAGE_MASK 0x0040U /* CURVE_CONFIG STGS: 1 = 2-stage */
#define NPB_CURVE_CONFIG_FV_TIMEOUT_MASK 0x0400U /* CURVE_CONFIG FVTOE */
/* Bits a curve write may change: CUVS, TCS, STGS, CUVE, CCTOE, CVTOE, FVTOE.
 * Everything else, including RSTE, is kept from the charger's own value. */
#define NPB_CURVE_CONFIG_WRITABLE_MASK 0x07CFU

/* NPB-1200-48 curve limits, in the raw register units below. */
#define NPB_CURVE_CC_MIN_RAW      360U
#define NPB_CURVE_CC_MAX_RAW      1800U
#define NPB_CURVE_TC_MIN_RAW      36U
#define NPB_CURVE_TC_MAX_RAW      540U
#define NPB_CURVE_VOLTAGE_MIN_RAW 4200U
#define NPB_CURVE_VOLTAGE_MAX_RAW 8000U
#define NPB_CURVE_TIMEOUT_MIN     60U
#define NPB_CURVE_TIMEOUT_MAX     6000U

/* Complete charge curve. Voltages are 0.01 V, currents 0.01 A, timeouts minutes. */
typedef struct {
    uint16_t cc;
    uint16_t tc;
    uint16_t cv;
    uint16_t fv;
    uint16_t ccTimeout;
    uint16_t cvTimeout;
    uint16_t fvTimeout;
    uint16_t config;
} NPB_Curve_t;

typedef struct {
    char manufacturer[13];
    char model[13];
    char date[7];
    char serial[13];
    uint8_t revision[6];
} NPB_Identity_t;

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

bool NPB_ReadCurve(NPB_Curve_t *curve);
bool NPB_ReadIdentity(NPB_Identity_t *identity);
const char *NPB_ValidateCurve(const NPB_Curve_t *curve);
bool NPB_WriteCurve(const NPB_Curve_t *curve, bool *configChanged, const char **failedStep);

void NPB_ReadSettings(void);
void NPB_PrintBusStatus(void);

#endif
