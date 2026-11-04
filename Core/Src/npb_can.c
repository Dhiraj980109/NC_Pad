/* ============================================================
 * npb_can.c  --  for STM32G474RE (FDCAN peripheral)
 *
 * Same logic as your ESP32 code, just using the FDCAN HAL calls
 * instead of TWAI calls. Function names are unchanged, so
 * npb_menu.c does not need to change at all.
 *
 *   ESP32 twai_transmit   -> HAL_FDCAN_AddMessageToTxFifoQ
 *   ESP32 twai_receive    -> HAL_FDCAN_GetRxMessage (polled on FIFO0)
 *
 * We run FDCAN in "Classic CAN" mode (FDCAN_CLASSIC_CAN, BRS off),
 * because the NPB-1200-48 only understands normal CAN 2.0B frames,
 * not CAN-FD frames.
 * ============================================================ */

#include "npb_can.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

static FDCAN_HandleTypeDef *s_hfdcan;

/* ============================================================
 * CAN SETUP
 * ============================================================ */
void NPB_CAN_Init(FDCAN_HandleTypeDef *hfdcan)
{
    s_hfdcan = hfdcan;

    /* Accept-all filter: mask = 0 means "any bit can be anything",
     * so every extended-ID frame lands in RX FIFO0. We still check
     * the exact ID in software in NPB_ReadParameter(), same as the
     * ESP32 version did. */
    FDCAN_FilterTypeDef filter = {0};
    filter.IdType       = FDCAN_EXTENDED_ID;
    filter.FilterIndex  = 0;
    filter.FilterType   = FDCAN_FILTER_MASK;
    filter.FilterConfig = FDCAN_FILTER_TO_RXFIFO0;
    filter.FilterID1    = 0x00000000;   /* ID bits  */
    filter.FilterID2    = 0x00000000;   /* mask bits (0 = don't care) */

    if (HAL_FDCAN_ConfigFilter(s_hfdcan, &filter) != HAL_OK)
    {
        printf("FDCAN filter config failed\r\n");
        while (1) { }
    }

    /* Any extended-ID frame that (in theory) didn't match a filter
     * still gets accepted into FIFO0, instead of silently dropped. */
    if (HAL_FDCAN_ConfigGlobalFilter(s_hfdcan,
            FDCAN_ACCEPT_IN_RX_FIFO0,  /* non-matching standard frames */
            FDCAN_ACCEPT_IN_RX_FIFO0,  /* non-matching extended frames */
            FDCAN_FILTER_REMOTE,
            FDCAN_FILTER_REMOTE) != HAL_OK)
    {
        printf("FDCAN global filter config failed\r\n");
        while (1) { }
    }

    if (HAL_FDCAN_Start(s_hfdcan) != HAL_OK)
    {
        printf("FDCAN start failed\r\n");
        while (1) { }
    }

    printf("FDCAN started\r\n");
}

/* ============================================================
 * WRITE VALUE TO NPB
 * ============================================================ */
bool NPB_WriteParameter(uint16_t command, uint16_t value)
{
    FDCAN_TxHeaderTypeDef txHeader = {0};
    uint8_t data[4] = {0};
    uint32_t payloadBytes = (command == CMD_OPERATION) ? 3U : 4U;

    txHeader.Identifier          = NPB_TX_ID;
    txHeader.IdType              = FDCAN_EXTENDED_ID;
    txHeader.TxFrameType         = FDCAN_DATA_FRAME;
    txHeader.DataLength          = (command == CMD_OPERATION)
                                 ? FDCAN_DLC_BYTES_3
                                 : FDCAN_DLC_BYTES_4;
    txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
    txHeader.BitRateSwitch       = FDCAN_BRS_OFF;
    txHeader.FDFormat            = FDCAN_CLASSIC_CAN;
    txHeader.TxEventFifoControl  = FDCAN_NO_TX_EVENTS;
    txHeader.MessageMarker       = 0;

    /* Command, little endian */
    data[0] = command & 0xFF;
    data[1] = (command >> 8) & 0xFF;

    /* Values are little-endian. OPERATION is one byte per NPB protocol;
     * the other writable parameters in this module use two bytes. */
    data[2] = value & 0xFF;
    data[3] = (value >> 8) & 0xFF;

    printf("\r\nSending CAN WRITE:\r\n");
    printf("ID   : 0x%06lX\r\n", (unsigned long)NPB_TX_ID);
    printf("DLC  : %lu bytes\r\n", (unsigned long)payloadBytes);
    printf("DATA :");
    for (uint32_t i = 0; i < payloadBytes; i++)
    {
        printf(" %02X", data[i]);
    }
    printf("\r\n");

    uint32_t start = HAL_GetTick();
    while (HAL_FDCAN_GetTxFifoFreeLevel(s_hfdcan) == 0)
    {
        if (HAL_GetTick() - start > 1000)
        {
            printf("CAN transmit failed: TX FIFO full\r\n");
            return false;
        }
    }

    if (HAL_FDCAN_AddMessageToTxFifoQ(s_hfdcan, &txHeader, data) != HAL_OK)
    {
        printf("CAN transmit failed\r\n");
        return false;
    }

    printf("CAN WRITE SENT\r\n");
    return true;
}

/* ============================================================
 * READ RESPONSE
 *
 * Copies the bytes after the 2-byte echoed command into payload.
 * ============================================================ */
static bool NPB_ReadPayload(uint16_t command, uint8_t *payload, uint32_t payloadSize,
                            uint32_t *payloadLength, uint32_t timeout_ms)
{
    /* Send read command (2 data bytes, same as ESP32 version) */
    FDCAN_TxHeaderTypeDef txHeader = {0};
    uint8_t txData[2];

    txHeader.Identifier          = NPB_TX_ID;
    txHeader.IdType              = FDCAN_EXTENDED_ID;
    txHeader.TxFrameType         = FDCAN_DATA_FRAME;
    txHeader.DataLength          = FDCAN_DLC_BYTES_2;
    txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
    txHeader.BitRateSwitch       = FDCAN_BRS_OFF;
    txHeader.FDFormat            = FDCAN_CLASSIC_CAN;
    txHeader.TxEventFifoControl  = FDCAN_NO_TX_EVENTS;
    txHeader.MessageMarker       = 0;

    txData[0] = command & 0xFF;
    txData[1] = (command >> 8) & 0xFF;

    uint32_t mbStart = HAL_GetTick();
    while (HAL_FDCAN_GetTxFifoFreeLevel(s_hfdcan) == 0)
    {
        if (HAL_GetTick() - mbStart > 1000)
            return false;
    }

    if (HAL_FDCAN_AddMessageToTxFifoQ(s_hfdcan, &txHeader, txData) != HAL_OK)
        return false;

    /* Wait for response */
    uint32_t startTime = HAL_GetTick();

    while (HAL_GetTick() - startTime < timeout_ms)
    {
        if (HAL_FDCAN_GetRxFifoFillLevel(s_hfdcan, FDCAN_RX_FIFO0) == 0)
            continue;

        FDCAN_RxHeaderTypeDef rxHeader;
        uint8_t rxData[64] = {0};

        if (HAL_FDCAN_GetRxMessage(s_hfdcan, FDCAN_RX_FIFO0, &rxHeader, rxData) != HAL_OK)
            continue;

        if (rxHeader.IdType != FDCAN_EXTENDED_ID)
        {
            printf("RX: Standard ID - ignored\r\n");
            continue;
        }

        /* HAL stores the DLC code in DataLength (0..15), not a byte count.
         * Decode it before printing so bytes outside the received payload
         * are never mistaken for charger data. */
        static const uint8_t dlcBytes[16] = {
            0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U,
            8U, 12U, 16U, 20U, 24U, 32U, 48U, 64U
        };
        uint32_t payloadBytes = dlcBytes[rxHeader.DataLength & 0x0FU];

        /* Print every received frame */
        printf("\r\nRX ID: 0x%08lX\r\n",
               (unsigned long)rxHeader.Identifier);
        printf("RX DLC code: %lu (%lu bytes)\r\n",
               (unsigned long)rxHeader.DataLength,
               (unsigned long)payloadBytes);
        printf("RX DATA:");
        for (uint32_t i = 0; i < payloadBytes; i++)
        {
            printf(" %02X", rxData[i]);
        }

        printf("\r\n");

        /* Check NPB response ID */
        if (rxHeader.Identifier != NPB_RX_ID)
        {
            printf("RX ID does not match expected NPB ID: 0x%08lX\r\n",
                   (unsigned long)NPB_RX_ID);
            continue;
        }

        /* Responses contain the 2-byte command followed by the value.
         * Operation status is returned as a single byte (DLC 3); CV/CC
         * values use two bytes (DLC 4 or greater). */
        if (payloadBytes < 3U)
        {
            printf("RX frame too short\r\n");
            continue;
        }

        /* Decode returned command */
        uint16_t receivedCommand =
            rxData[0] |
            ((uint16_t)rxData[1] << 8);

        printf("Received command: 0x%04X\r\n",
               receivedCommand);

        printf("Expected command: 0x%04X\r\n",
               command);

        /* Check command */
        if (receivedCommand != command)
        {
            printf("Command mismatch\r\n");
            continue;
        }

        *payloadLength = payloadBytes - 2U;
        if (*payloadLength > payloadSize)
        {
            *payloadLength = payloadSize;
        }
        memcpy(payload, &rxData[2], *payloadLength);

        return true;
    }

    return false;
}

bool NPB_ReadParameter(uint16_t command, uint16_t *value, uint32_t timeout_ms)
{
    uint8_t payload[2] = {0};
    uint32_t payloadLength = 0U;

    if (!NPB_ReadPayload(command, payload, sizeof(payload), &payloadLength, timeout_ms))
        return false;

    /* Decode one-byte status values and two-byte parameter values. */
    *value = payload[0];
    if (payloadLength >= 2U)
    {
        *value |= ((uint16_t)payload[1] << 8);
    }

    printf("Raw value: 0x%04X = %u\r\n",
           *value,
           *value);

    return true;
}

/* ============================================================
 * SET VOLTAGE
 * ============================================================ */
bool NPB_SetVoltage(float voltage)
{
    if (voltage < 42.0f || voltage > 80.0f)
    {
        printf("ERROR: Voltage must be between 42 and 80 V.\r\n");
        return false;
    }

    uint16_t raw = (uint16_t)lroundf(voltage * 100.0f);

    printf("\r\n================================\r\n");
    printf("SETTING OUTPUT VOLTAGE\r\n");
    printf("================================\r\n");
    printf("Voltage: %.2f V\r\n", voltage); // @suppress("Float formatting support")
    printf("Raw: 0x%04X\r\n", raw);

    if (!NPB_WriteParameter(CMD_CURVE_CV, raw))
        return false;
    uint16_t actual = 0U;
    HAL_Delay(50U);
    if (!NPB_ReadParameter(CMD_CURVE_CV, &actual, 1000U))
    {
        printf("[NPB] CV write sent but read-back failed; profile not accepted\r\n");
        return false;
    }
    printf("CV Setting: %u.%02u V\r\n", actual / 100U, actual % 100U);
    if (actual != raw)
    {
        printf("[NPB] CV read-back mismatch: requested %.2f V, charger reports %.2f V\r\n",
               (double)voltage, (double)actual / 100.0);
        return false;
    }
    printf("[NPB] CV write verified\r\n");
    return true;
}

/* ============================================================
 * SET CURRENT
 * ============================================================ */
bool NPB_SetCurrent(float current)
{
    if (current < 0.0f || current > 18.0f)
    {
        printf("ERROR: Current must be between 0 and 18 A.\r\n");
        return false;
    }

    uint16_t raw = (uint16_t)lroundf(current * 100.0f);

    printf("\r\n================================\r\n");
    printf("SETTING OUTPUT CURRENT\r\n");
    printf("================================\r\n");
    printf("Current: %.2f A\r\n", current); // @suppress("Float formatting support")
    printf("Raw: 0x%04X\r\n", raw);

    if (!NPB_WriteParameter(CMD_CURVE_CC, raw))
        return false;
    uint16_t actual = 0U;
    HAL_Delay(50U);
    if (!NPB_ReadParameter(CMD_CURVE_CC, &actual, 1000U))
    {
        printf("[NPB] CC write sent but read-back failed; profile not accepted\r\n");
        return false;
    }
    printf("CC Setting: %u.%02u A\r\n", actual / 100U, actual % 100U);
    if (actual != raw)
    {
        printf("[NPB] CC read-back mismatch: requested %.2f A, charger reports %.2f A\r\n",
               (double)current, (double)actual / 100.0);
        return false;
    }
    printf("[NPB] CC write verified\r\n");
    return true;
}


/* ============================================================
 * NPB OPERATION CONTROL
 * ============================================================ */
bool NPB_SetOperation(bool on)
{
    /* NPB operation command: 0 = OFF, 1 = ON. */
    printf("[NPB] Operation -> %s\r\n", on ? "ON" : "OFF");
    return NPB_WriteParameter(CMD_OPERATION, on ? 1U : 0U);
}

bool NPB_GetOperation(bool *on, uint32_t timeout_ms)
{
    uint16_t value = 0U;

    if (on == NULL)
        return false;

    if (!NPB_ReadParameter(CMD_OPERATION, &value, timeout_ms))
        return false;

    *on = (value != 0U);
    return true;
}

bool NPB_GetChargeStatus(uint16_t *status, uint32_t timeout_ms)
{
    if (status == NULL)
        return false;

    return NPB_ReadParameter(CMD_CHG_STATUS, status, timeout_ms);
}

/* Configure the NPB's documented autonomous restart-after-full feature.
 * The caller must have the charger operation OFF before calling this. */
bool NPB_EnsureFullRestart(float restart_voltage)
{
    if (restart_voltage < 42.0f || restart_voltage > 80.0f)
    {
        printf("[NPB] Invalid full-restart voltage: %.2f V\r\n", (double)restart_voltage);
        return false;
    }

    uint16_t config = 0U;
    uint16_t restartRaw = (uint16_t)lroundf(restart_voltage * 100.0f);
    uint16_t actualRestartRaw = 0U;
    uint16_t verifyConfig = 0U;
    uint16_t verifyRestartRaw = 0U;
    bool restartEnableWritten = false;

    if (!NPB_ReadParameter(CMD_CURVE_CONFIG, &config, 1000U))
    {
        printf("[NPB] CURVE_CONFIG read failed; cannot enable automatic restart\r\n");
        return false;
    }
    if ((config & NPB_CURVE_CONFIG_CURVE_MODE_MASK) == 0U)
    {
        printf("[NPB] Charger is not in curve mode (CURVE_CONFIG=0x%04X); automatic restart unavailable\r\n",
               config);
        return false;
    }

    if (!NPB_ReadParameter(CMD_CHG_RST_VBAT, &actualRestartRaw, 1000U))
    {
        printf("[NPB] CHG_RST_VBAT read failed\r\n");
        return false;
    }

    if (actualRestartRaw != restartRaw)
    {
        printf("[NPB] Setting automatic restart voltage: %.2f V -> %.2f V\r\n",
               (double)actualRestartRaw / 100.0, (double)restart_voltage);
        if (!NPB_WriteParameter(CMD_CHG_RST_VBAT, restartRaw))
            return false;
    }

    if ((config & NPB_CURVE_CONFIG_RESTART_ENABLE_MASK) == 0U)
    {
        uint16_t enabledConfig = config | NPB_CURVE_CONFIG_RESTART_ENABLE_MASK;
        printf("[NPB] Enabling restart-after-full (CURVE_CONFIG 0x%04X -> 0x%04X)\r\n",
               config, enabledConfig);
        if (!NPB_WriteParameter(CMD_CURVE_CONFIG, enabledConfig))
            return false;
        restartEnableWritten = true;
    }

    HAL_Delay(50U);
    if (!NPB_ReadParameter(CMD_CURVE_CONFIG, &verifyConfig, 1000U) ||
        !NPB_ReadParameter(CMD_CHG_RST_VBAT, &verifyRestartRaw, 1000U))
    {
        printf("[NPB] Automatic restart setting read-back failed\r\n");
        return false;
    }

    bool enabled = ((verifyConfig & NPB_CURVE_CONFIG_CURVE_MODE_MASK) != 0U) &&
                   ((verifyConfig & NPB_CURVE_CONFIG_RESTART_ENABLE_MASK) != 0U);
    bool voltageOk = (verifyRestartRaw == restartRaw);
    printf("[NPB] Full restart: %s | threshold=%.2f V\r\n",
           (enabled && voltageOk) ? "verified" : "NOT verified",
           (double)verifyRestartRaw / 100.0);
    if (restartEnableWritten)
    {
        printf("[NPB] RSTE was just enabled. The NPB manual requires one AC power cycle for CURVE_CONFIG changes to take effect.\r\n");
    }
    return enabled && voltageOk;
}

/* ============================================================
 * ENSURE CV / CC SETTINGS
 *
 * Read both settings. If either is outside tolerance, write only
 * the incorrect setting(s), then read BOTH settings again.
 * The charger must remain OFF while this is being performed.
 * ============================================================ */
bool NPB_ReadChargingSettings(float *cv, float *cc)
{
    uint16_t rawCv = 0U;
    uint16_t rawCc = 0U;

    if (cv == NULL || cc == NULL)
        return false;

    if (!NPB_ReadParameter(CMD_CURVE_CV, &rawCv, 1000U))
    {
        printf("[NPB] CV read failed\r\n");
        return false;
    }

    HAL_Delay(50U);

    if (!NPB_ReadParameter(CMD_CURVE_CC, &rawCc, 1000U))
    {
        printf("[NPB] CC read failed\r\n");
        return false;
    }

    *cv = ((float)rawCv) / 100.0f;
    *cc = ((float)rawCc) / 100.0f;

    printf("[NPB] Read settings: CV=%.2f V | CC=%.2f A\r\n",
           (double)*cv, (double)*cc);

    return true;
}

bool NPB_VerifyChargingSettings(float expected_cv,
                                float expected_cc,
                                float cv_tolerance,
                                float cc_tolerance)
{
    float actual_cv = 0.0f;
    float actual_cc = 0.0f;

    if (!NPB_ReadChargingSettings(&actual_cv, &actual_cc))
        return false;

    bool cv_ok = fabsf(actual_cv - expected_cv) <= cv_tolerance;
    bool cc_ok = fabsf(actual_cc - expected_cc) <= cc_tolerance;

    printf("[NPB] CV: %.2f V %s | CC: %.2f A %s\r\n",
           (double)actual_cv, cv_ok ? "OK" : "MISMATCH",
           (double)actual_cc, cc_ok ? "OK" : "MISMATCH");

    return cv_ok && cc_ok;
}

bool NPB_EnsureChargingSettings(float expected_cv,
                                float expected_cc,
                                float cv_tolerance,
                                float cc_tolerance)
{
    float actual_cv = 0.0f;
    float actual_cc = 0.0f;
    bool cv_ok;
    bool cc_ok;

    printf("\r\n[NPB] ===== VERIFY CHARGING SETTINGS =====\r\n");
    printf("[NPB] Required: CV=%.2f V | CC=%.2f A\r\n",
           (double)expected_cv, (double)expected_cc);

    if (!NPB_ReadChargingSettings(&actual_cv, &actual_cc))
    {
        printf("[NPB] Initial setting read FAILED\r\n");
        return false;
    }

    cv_ok = fabsf(actual_cv - expected_cv) <= cv_tolerance;
    cc_ok = fabsf(actual_cc - expected_cc) <= cc_tolerance;

    if (!cv_ok)
    {
        printf("[NPB] CV mismatch: %.2f V -> %.2f V\r\n",
               (double)actual_cv, (double)expected_cv);

        if (!NPB_SetVoltage(expected_cv))
        {
            printf("[NPB] CV write FAILED\r\n");
            return false;
        }
    }
    else
    {
        printf("[NPB] CV already correct: %.2f V\r\n",
               (double)actual_cv);
    }

    if (!cc_ok)
    {
        printf("[NPB] CC mismatch: %.2f A -> %.2f A\r\n",
               (double)actual_cc, (double)expected_cc);

        if (!NPB_SetCurrent(expected_cc))
        {
            printf("[NPB] CC write FAILED\r\n");
            return false;
        }
    }
    else
    {
        printf("[NPB] CC already correct: %.2f A\r\n",
               (double)actual_cc);
    }

    if (cv_ok && cc_ok)
    {
        printf("[NPB] CV/CC already match required values\r\n");
        return true;
    }

    /* Give the NPB time to apply the changed charging parameters. */
    HAL_Delay(100U);

    printf("[NPB] Re-reading CV and CC after correction...\r\n");

    if (!NPB_ReadChargingSettings(&actual_cv, &actual_cc))
    {
        printf("[NPB] Re-verification READ FAILED\r\n");
        return false;
    }

    cv_ok = fabsf(actual_cv - expected_cv) <= cv_tolerance;
    cc_ok = fabsf(actual_cc - expected_cc) <= cc_tolerance;

    printf("[NPB] Final verification: CV=%.2f V [%s], CC=%.2f A [%s]\r\n",
           (double)actual_cv, cv_ok ? "OK" : "FAIL",
           (double)actual_cc, cc_ok ? "OK" : "FAIL");

    if (!cv_ok || !cc_ok)
    {
        printf("[NPB] CV/CC verification FAILED - charger must remain OFF\r\n");
        return false;
    }

    printf("[NPB] CV/CC verification PASSED\r\n");
    return true;
}

/* ============================================================
 * COMPLETE CHARGE CURVE
 *
 * The charger keeps these registers across power cycles, so a
 * write is verified by read-back and skips values already held.
 * Register order matches Mean Well's SBP-001 programmer.
 * ============================================================ */
#define NPB_CURVE_REGISTER_GAP_MS 50U
#define NPB_CURVE_READ_TIMEOUT_MS 250U

static bool NPB_ReadCurveRegister(uint16_t command, uint16_t *value)
{
    HAL_Delay(NPB_CURVE_REGISTER_GAP_MS);
    return NPB_ReadParameter(command, value, NPB_CURVE_READ_TIMEOUT_MS);
}

bool NPB_ReadCurve(NPB_Curve_t *curve)
{
    if (curve == NULL)
        return false;

    return NPB_ReadCurveRegister(CMD_CURVE_CC, &curve->cc) &&
           NPB_ReadCurveRegister(CMD_CURVE_CV, &curve->cv) &&
           NPB_ReadCurveRegister(CMD_CURVE_FV, &curve->fv) &&
           NPB_ReadCurveRegister(CMD_CURVE_TC, &curve->tc) &&
           NPB_ReadCurveRegister(CMD_CURVE_CONFIG, &curve->config) &&
           NPB_ReadCurveRegister(CMD_CURVE_CC_TIMEOUT, &curve->ccTimeout) &&
           NPB_ReadCurveRegister(CMD_CURVE_CV_TIMEOUT, &curve->cvTimeout) &&
           NPB_ReadCurveRegister(CMD_CURVE_FV_TIMEOUT, &curve->fvTimeout);
}

/* MFR registers hold 6 bytes each; long fields span two registers. Text is
 * cleaned for the status line: anything unprintable or '|' becomes '?'. */
static bool NPB_ReadText(uint16_t command, char *text)
{
    uint8_t payload[6] = {0};
    uint32_t payloadLength = 0U;

    HAL_Delay(NPB_CURVE_REGISTER_GAP_MS);
    if (!NPB_ReadPayload(command, payload, sizeof(payload), &payloadLength,
                         NPB_CURVE_READ_TIMEOUT_MS) ||
        payloadLength != sizeof(payload))
    {
        return false;
    }
    for (uint32_t i = 0U; i < sizeof(payload); i++)
    {
        bool printable = (payload[i] >= 0x20U && payload[i] < 0x7FU && payload[i] != '|');
        text[i] = printable ? (char)payload[i] : '?';
    }
    text[sizeof(payload)] = '\0';
    return true;
}

bool NPB_ReadIdentity(NPB_Identity_t *identity)
{
    uint32_t revisionLength = 0U;

    if (identity == NULL)
        return false;

    memset(identity, 0, sizeof(*identity));
    if (!NPB_ReadText(CMD_MFR_MODEL_B0B5, &identity->model[0]) ||
        !NPB_ReadText(CMD_MFR_MODEL_B6B11, &identity->model[6]) ||
        !NPB_ReadText(CMD_MFR_ID_B0B5, &identity->manufacturer[0]) ||
        !NPB_ReadText(CMD_MFR_ID_B6B11, &identity->manufacturer[6]) ||
        !NPB_ReadText(CMD_MFR_DATE, identity->date) ||
        !NPB_ReadText(CMD_MFR_SERIAL_B0B5, &identity->serial[0]) ||
        !NPB_ReadText(CMD_MFR_SERIAL_B6B11, &identity->serial[6]))
    {
        return false;
    }
    HAL_Delay(NPB_CURVE_REGISTER_GAP_MS);
    return NPB_ReadPayload(CMD_MFR_REVISION, identity->revision, sizeof(identity->revision),
                           &revisionLength, NPB_CURVE_READ_TIMEOUT_MS);
}

/* Returns NULL when valid, else a short reason. These are the limits and
 * cross-checks the SBP-001 programmer applies to an NPB-1200-48. */
const char *NPB_ValidateCurve(const NPB_Curve_t *curve)
{
    if (curve == NULL)
        return "missing curve";
    if (curve->cc < NPB_CURVE_CC_MIN_RAW || curve->cc > NPB_CURVE_CC_MAX_RAW)
        return "CC out of range";
    if (curve->tc < NPB_CURVE_TC_MIN_RAW || curve->tc > NPB_CURVE_TC_MAX_RAW)
        return "TC out of range";
    if (curve->tc > curve->cc)
        return "TC above CC";
    if (curve->cv < NPB_CURVE_VOLTAGE_MIN_RAW || curve->cv > NPB_CURVE_VOLTAGE_MAX_RAW)
        return "CV out of range";
    if (curve->fv < NPB_CURVE_VOLTAGE_MIN_RAW || curve->fv > NPB_CURVE_VOLTAGE_MAX_RAW)
        return "FV out of range";
    if (curve->fv > curve->cv)
        return "FV above CV";
    if (curve->ccTimeout < NPB_CURVE_TIMEOUT_MIN || curve->ccTimeout > NPB_CURVE_TIMEOUT_MAX ||
        curve->cvTimeout < NPB_CURVE_TIMEOUT_MIN || curve->cvTimeout > NPB_CURVE_TIMEOUT_MAX ||
        curve->fvTimeout < NPB_CURVE_TIMEOUT_MIN || curve->fvTimeout > NPB_CURVE_TIMEOUT_MAX)
        return "timeout out of range";
    if ((curve->config & (uint16_t)~NPB_CURVE_CONFIG_WRITABLE_MASK) != 0U)
        return "config has reserved bits";
    if ((curve->config & NPB_CURVE_CONFIG_TWO_STAGE_MASK) != 0U &&
        (curve->config & NPB_CURVE_CONFIG_FV_TIMEOUT_MASK) != 0U)
        return "float timeout set in 2-stage mode";
    return NULL;
}

static bool NPB_WriteCurveRegister(uint16_t command, uint16_t held, uint16_t wanted)
{
    uint16_t actual = 0U;

    if (held == wanted)
        return true;
    if (!NPB_WriteParameter(command, wanted))
        return false;
    return NPB_ReadCurveRegister(command, &actual) && (actual == wanted);
}

/* The caller must have confirmed the charger OFF. On failure, registers
 * before *failedStep have already changed; read the curve back to see them. */
bool NPB_WriteCurve(const NPB_Curve_t *curve, bool *configChanged, const char **failedStep)
{
    NPB_Curve_t held;

    *configChanged = false;
    *failedStep = "read";
    if (!NPB_ReadCurve(&held))
        return false;

    /* The SBP-001 builds this word from zero; keep RSTE and any other bit
       this firmware does not manage. */
    uint16_t config = (held.config & (uint16_t)~NPB_CURVE_CONFIG_WRITABLE_MASK) |
                      (curve->config & NPB_CURVE_CONFIG_WRITABLE_MASK);

    const struct {
        uint16_t command;
        uint16_t held;
        uint16_t wanted;
        const char *name;
    } steps[] = {
        { CMD_CURVE_CC,         held.cc,        curve->cc,        "CC" },
        { CMD_CURVE_CV,         held.cv,        curve->cv,        "CV" },
        { CMD_CURVE_FV,         held.fv,        curve->fv,        "FV" },
        { CMD_CURVE_TC,         held.tc,        curve->tc,        "TC" },
        { CMD_CURVE_CONFIG,     held.config,    config,           "CONFIG" },
        { CMD_CURVE_CC_TIMEOUT, held.ccTimeout, curve->ccTimeout, "CC_TIMEOUT" },
        { CMD_CURVE_CV_TIMEOUT, held.cvTimeout, curve->cvTimeout, "CV_TIMEOUT" },
        { CMD_CURVE_FV_TIMEOUT, held.fvTimeout, curve->fvTimeout, "FV_TIMEOUT" },
    };

    for (uint32_t i = 0U; i < sizeof(steps) / sizeof(steps[0]); i++)
    {
        *failedStep = steps[i].name;
        if (!NPB_WriteCurveRegister(steps[i].command, steps[i].held, steps[i].wanted))
            return false;
    }

    *failedStep = NULL;
    *configChanged = (config != held.config);
    return true;
}

/* ============================================================
 * READ CURRENT SETTINGS
 * ============================================================ */
void NPB_ReadSettings(void)
{
    uint16_t value;
    bool anyFailed = false;

    printf("\r\n================================\r\n");
    printf("CURRENT NPB SETTINGS\r\n");
    printf("================================\r\n");

    /* CV Setting */
    if (NPB_ReadParameter(CMD_CURVE_CV, &value, 1000))
    {
        printf("CV Setting: %u.%02u V\r\n",
               value / 100,
               value % 100);
    }
    else
    {
        printf("CV Setting: NO RESPONSE\r\n");
        anyFailed = true;
    }

    HAL_Delay(50);

    /* CC Setting */
    if (NPB_ReadParameter(CMD_CURVE_CC, &value, 1000))
    {
        printf("CC Setting: %u.%02u A\r\n",
               value / 100,
               value % 100);
    }
    else
    {
        printf("CC Setting: NO RESPONSE\r\n");
        anyFailed = true;
    }

    HAL_Delay(50);

    /* Output Voltage */
    if (NPB_ReadParameter(CMD_READ_VOUT, &value, 1000))
    {
        /* READ_VOUT uses 0.01 V units per the NPB CANBus protocol, like
           READ_IOUT (a raw 65 with the output off reads as 0.65 V). */
        printf("Output Voltage: %u.%02u V\r\n",
               value / 100U,
               value % 100U);
    }
    else
    {
        printf("Output Voltage: NO RESPONSE\r\n");
        anyFailed = true;
    }

    HAL_Delay(50);

    /* Output Current */
    if (NPB_ReadParameter(CMD_READ_IOUT, &value, 1000))
    {
        /* READ_IOUT uses 0.01 A units per the NPB CANBus protocol. */
        printf("Output Current: %u.%02u A\r\n",
               value / 100U,
               value % 100U);
    }
    else
    {
        printf("Output Current: NO RESPONSE\r\n");
        anyFailed = true;
    }

    if (anyFailed)
    {
        NPB_PrintBusStatus();
    }
}

/* ============================================================
 * DIAGNOSTIC: FDCAN bus/error status
 * ============================================================ */
void NPB_PrintBusStatus(void)
{
    FDCAN_ProtocolStatusTypeDef status;
    uint32_t txFree = HAL_FDCAN_GetTxFifoFreeLevel(s_hfdcan);
    uint32_t rxLevel = HAL_FDCAN_GetRxFifoFillLevel(s_hfdcan, FDCAN_RX_FIFO0);

    HAL_FDCAN_GetProtocolStatus(s_hfdcan, &status);

    printf("\r\n---- FDCAN bus status ----\r\n");
    printf("Bus-off        : %s\r\n", status.BusOff ? "YES (bus is off!)" : "no");
    printf("Error passive  : %s\r\n", status.ErrorPassive ? "YES" : "no");
    printf("Warning state  : %s\r\n", status.Warning ? "YES" : "no");
    printf("Last error code: %lu", (unsigned long)status.LastErrorCode);

    switch (status.LastErrorCode)
    {
        case FDCAN_PROTOCOL_ERROR_NONE:      printf(" (none)\r\n"); break;
        case FDCAN_PROTOCOL_ERROR_STUFF:     printf(" (stuff error)\r\n"); break;
        case FDCAN_PROTOCOL_ERROR_FORM:      printf(" (form error)\r\n"); break;
        case FDCAN_PROTOCOL_ERROR_ACK:
            printf(" (NO ACK -- frames are transmitting, but nothing on\r\n"
                   "  the bus is acknowledging them. Check: wiring/CANH-CANL\r\n"
                   "  not swapped, termination resistors present, common\r\n"
                   "  ground to NPB GND-AUX, MCP2562 powered + STBY grounded,\r\n"
                   "  and that the NPB address (0x03) actually matches its\r\n"
                   "  A0/A1 strapping.)\r\n");
            break;
        case FDCAN_PROTOCOL_ERROR_BIT1:      printf(" (bit1 error)\r\n"); break;
        case FDCAN_PROTOCOL_ERROR_BIT0:      printf(" (bit0 error)\r\n"); break;
        case FDCAN_PROTOCOL_ERROR_CRC:       printf(" (CRC error)\r\n"); break;
        default:                             printf(" (other)\r\n"); break;
    }

    printf("TX FIFO free   : %lu\r\n", (unsigned long)txFree);
    printf("RX FIFO level  : %lu\r\n", (unsigned long)rxLevel);
    printf("---------------------------\r\n");
}
