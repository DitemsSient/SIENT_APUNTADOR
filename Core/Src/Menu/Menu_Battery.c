/**
 * @file    Menu_Battery.c
 * @brief   Battery screen — porcentaje de bateria de Mira / Sensores.
 *
 * @details Nivel 1 (BATTERY_MENU): Mira / Sensores / Salir.
 *          - Mira: lee BatGauge_Update() en vivo (BQ27441) y muestra el %.
 *          - Sensores: requiere Bluetooth conectado (igual que Test HW,
 *            TESTHW_SENSORES_NO_BT) -- manda "$BAT_SN\r" y espera la
 *            respuesta "$ACKBAT_SN<pct>\r" de la MASTER (mismo estilo que
 *            "$MAC\r" -> "$ACKMAC<mac>\r", ver memorias_librerias.md).
 *
 * @date    November 30, 2026
 * @author  César Pérez
 * @version 1.1.0
 */

#include "Menu/Menu_Screens.h"
#include "Display_Oled/Display_Comands.h"
#include "Display_Oled/Display_Fonts.h"
#include "Inicializacion.h"
#include "BatteryMonitor.h"
#include "Bluetooth.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

extern Bt_Handle_t Bluetooth;

/* ========================  CONSTANTS  ====================================== */

#define BATTERY_MENU_OPTS   3U

static const char *battery_opts[BATTERY_MENU_OPTS] = {
    "Mira",
    "Sensores",
    "Salir"
};

#define BATTERY_SENS_NO_BT_MS      3000U
#define BATTERY_SENS_TIMEOUT_MS    5000U
#define BATTERY_SENS_ACK_PREFIX    "ACKBAT_SN"

static uint8_t s_sens_bat_pct   = 0U;
static bool    s_sens_bat_error = false;

/**
 * @brief  Manda "$BAT_SN\r" a Sensores (via Bluetooth, huart1) y limpia el
 *         rx_buffer para esperar la respuesta.
 */
static void battery_send_bat_sn(void)
{
    static const uint8_t cmd[] = "$BAT_SN\r";
    Bt_ResetRx(&Bluetooth);
    Bt_Transmit(&Bluetooth, cmd, sizeof(cmd) - 1U);
}

/* ========================  DRAW  =========================================== */

void Screen_Battery_Draw(Menu_Handle_t *h)
{
    switch ((BatterySubState_e)h->sub_state) {

    case BATTERY_MENU: {
        ssd1306_clearDisplay();
        ssd1306_setTextSize(1U);
        ssd1306_setTextColor(WHITE);

        for (uint8_t i = 0U; i < BATTERY_MENU_OPTS; i++) {
            ssd1306_setCursor(0, (int16_t)(i * MENU_LINE_H));
            ssd1306_print((i == h->selected) ? "> " : "  ", &Font5x7);
            ssd1306_print(battery_opts[i], &Font5x7);
        }

        ssd1306_display();
        break;
    }

    case BATTERY_MIRA: {
        char buf[6];
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)Bateria.soc_pct);

        ssd1306_clearDisplay();
        ssd1306_setTextSize(1U);
        ssd1306_setTextColor(WHITE);

        ssd1306_printCentered("Mira", 2, &Font5x7);
        ssd1306_printCentered(Bateria.is_ready ? buf : "--%", 14, &Font5x7);
        ssd1306_setCursor(0, 24);
        ssd1306_print("> Salir", &Font4x6);

        ssd1306_display();
        break;
    }

    case BATTERY_SENS_NO_BT: {
        ssd1306_clearDisplay();
        ssd1306_setTextSize(1U);
        ssd1306_setTextColor(WHITE);
        ssd1306_printCentered("Bluetooth", 8, &Font5x7);
        ssd1306_printCentered("No conectado", 20, &Font5x7);
        ssd1306_display();

        if ((HAL_GetTick() - h->splash_tick) >= BATTERY_SENS_NO_BT_MS) {
            h->selected     = 0U;
            h->sub_state    = (uint8_t)BATTERY_MENU;
        }
        h->needs_redraw = true;
        break;
    }

    case BATTERY_SENS_ESPERANDO: {
        ssd1306_clearDisplay();
        ssd1306_setTextSize(1U);
        ssd1306_setTextColor(WHITE);
        ssd1306_printCentered("Sensores", 2, &Font5x7);
        ssd1306_printCentered("Esperando...", 14, &Font5x7);
        ssd1306_display();

        if (Bluetooth.rx_ready) {
            size_t prefix_len = strlen(BATTERY_SENS_ACK_PREFIX);
            if ((Bluetooth.rx_count > prefix_len) &&
                (strncmp((char *)Bluetooth.rx_buffer, BATTERY_SENS_ACK_PREFIX, prefix_len) == 0)) {
                long pct = strtol((char *)Bluetooth.rx_buffer + prefix_len, NULL, 10);
                s_sens_bat_pct   = (uint8_t)((pct < 0) ? 0 : ((pct > 100) ? 100 : pct));
                s_sens_bat_error = false;
            } else {
                s_sens_bat_error = true;
            }
            Bt_ResetRx(&Bluetooth);
            h->sub_state    = (uint8_t)BATTERY_SENS_SHOW;
            h->needs_redraw = true;

        } else if ((HAL_GetTick() - h->splash_tick) >= BATTERY_SENS_TIMEOUT_MS) {
            s_sens_bat_error = true;
            h->sub_state     = (uint8_t)BATTERY_SENS_SHOW;
            h->needs_redraw  = true;
        } else {
            h->needs_redraw = true;
        }
        break;
    }

    case BATTERY_SENS_SHOW: {
        char buf[6];
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)s_sens_bat_pct);

        ssd1306_clearDisplay();
        ssd1306_setTextSize(1U);
        ssd1306_setTextColor(WHITE);

        ssd1306_printCentered("Sensores", 2, &Font5x7);
        ssd1306_printCentered(s_sens_bat_error ? "Error" : buf, 14, &Font5x7);
        ssd1306_setCursor(0, 24);
        ssd1306_print("> Salir", &Font4x6);

        ssd1306_display();
        break;
    }
    }
}

/* ========================  INPUT  ========================================== */

void Screen_Battery_OnButton(Menu_Handle_t *h, MenuButton_e btn)
{
    switch ((BatterySubState_e)h->sub_state) {

    case BATTERY_MENU:
        if (btn == BTN_NAVIGATE) {
            h->selected++;
            if (h->selected >= BATTERY_MENU_OPTS) { h->selected = 0U; }
            h->needs_redraw = true;

        } else if (btn == BTN_ENTER) {
            switch (h->selected) {
                case 0U:    /* Mira */
                    BatGauge_Update(&Bateria);
                    h->sub_state    = (uint8_t)BATTERY_MIRA;
                    h->needs_redraw = true;
                    break;
                case 1U:    /* Sensores */
                    if (h->bt_connected) {
                        battery_send_bat_sn();
                        h->sub_state    = (uint8_t)BATTERY_SENS_ESPERANDO;
                        h->splash_tick  = HAL_GetTick();
                    } else {
                        h->sub_state    = (uint8_t)BATTERY_SENS_NO_BT;
                        h->splash_tick  = HAL_GetTick();
                    }
                    h->needs_redraw = true;
                    break;
                case 2U:    /* Salir */
                    Menu_GoTo(h, SCREEN_MAIN_MENU);
                    break;
                default:
                    break;
            }
        }
        break;

    case BATTERY_MIRA:
    case BATTERY_SENS_SHOW:
        if (btn == BTN_ENTER) {
            h->selected     = 0U;
            h->sub_state    = (uint8_t)BATTERY_MENU;
            h->needs_redraw = true;
        }
        break;

    case BATTERY_SENS_NO_BT:
    case BATTERY_SENS_ESPERANDO:
        /* No bloqueantes -- Draw() las hace avanzar solas (timeout o
         * respuesta recibida); aqui no hay nada que hacer con los botones. */
        break;
    }
}
