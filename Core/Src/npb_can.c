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
 * ============================================================ */
bool NPB_ReadParameter(uint16_t command, uint16_t *value, uint32_t timeout_ms)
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

        /* Decode one-byte status values and two-byte parameter values. */
        *value = rxData[2];
        if (payloadBytes >= 4U)
        {
            *value |= ((uint16_t)rxData[3] << 8);
        }

        printf("Raw value: 0x%04X = %u\r\n",
               *value,
               *value);

        return true;
    }

    return false;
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
