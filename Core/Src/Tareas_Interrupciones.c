/**
 * @file    Tareas_Interrupciones.c
 * @brief   Implementacion de tareas RTOS e interrupciones del firmware real.
 *
 * @date    August 28, 2026
 * @author  César Pérez
 * @version 1.0.0
 */

#include "Tareas_Interrupciones.h"
#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"
#include "Logger.h"
#include "I2C1_Bus.h"
#include "Inicializacion.h"
#include "SensorLuz_TSL2571.h"
#include "Multiplexor_CD4051B.h"
#include "BatteryMonitor.h"
#include "Transmsion_Laser_IR.h"
#include "Bluetooth.h"
#include "Menu/Menu_Screens.h"
#include "Secuencias_LED.h"
#include "Display_Oled/Display_Comands.h"
#include "Display_Oled/Display_Fonts.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/**
 * @brief  Imprime el log del ultimo disparo del gatillo si quedo pendiente.
 * @note   La ISR (HAL_GPIO_EXTI_Callback, Transmision_Laser_IR.c) sigue sin
 *         llamar Log_Print directamente -- deja la bandera y quien la
 *         revisa (MenuTask o ExerciseTask, la que este activa) imprime
 *         aqui, ya en contexto de tarea. Nota (7-sep-2026): con el Logger
 *         migrado a cola, Log_Print() ya seria tecnicamente ISR-safe
 *         (osMessageQueuePut con timeout 0 esta permitido desde ISR por el
 *         estandar CMSIS-RTOS2) -- se deja la bandera diferida de todos
 *         modos, funciona bien y no hay necesidad de tocar codigo de la
 *         ISR de maxima prioridad sin una razon concreta.
 */
/**
 * @brief  Si el gatillo se presiono sin balas disponibles, muestra "Sin
 *         balas" + parpadeo rojo (~2s, bloqueante) y deja lista la pantalla
 *         de stats para cuando el caller la vuelva a dibujar.
 * @return true si se manejo un aviso (el caller debe refrescar sus propios
 *         ticks de pantalla, ya que esto bloqueo un par de segundos).
 */
static bool gatillo_sin_balas_si_pendiente(void) {
    if (!gatillo_sin_balas_pendiente) { return false; }
    gatillo_sin_balas_pendiente = false;

    Log_Print("GATILLO", "Disparo sin balas -- descartado");

    ssd1306_clearDisplay();
    ssd1306_setTextSize(1U);
    ssd1306_setTextColor(WHITE);
    ssd1306_printCentered("Sin balas", 12, &Font5x7);
    ssd1306_display();

    SecuenciasLED_SinBalas();

    Exercise_DrawStatsPage();
    return true;
}

static void gatillo_log_si_pendiente(void) {
    if (gatillo_disparo_pendiente_log) {
        gatillo_disparo_pendiente_log = false;
        if (laser_calibration_mode) {
            Log_Print("GATILLO", "Calibracion enviada (0xAA55)");
        } else {
            Log_Printf("GATILLO", "Disparo enviado (orden=%u lora=%u) -- balas restantes=%u",
                       g_exercise_data.orden, g_exercise_data.lora, g_exercise_data.ammo);
        }
    }
}

/* ===========================================================================
 *  LoggerTask -- consume la cola del Logger y hace la transmision USB CDC
 *  real (bloqueante). Cuerpo publico Log_Task() vive en Logger.c; aqui solo
 *  se crea el hilo, igual que las demas tareas. Ver Logger.h para el porque
 *  del cambio de mutex a cola (7-sep-2026).
 * ===========================================================================
 */

static osThreadId_t s_loggerTaskHandle;
static const osThreadAttr_t s_loggerTask_attr = {
    .name       = "LoggerTask",
    .stack_size = 512U * 4U,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* ===========================================================================
 *  MenuTask
 * ===========================================================================
 */

#define MENU_TASK_PERIOD_MS   20U

static osThreadId_t s_menuTaskHandle;
static const osThreadAttr_t s_menuTask_attr = {
    .name       = "MenuTask",
    .stack_size = 512U * 4U,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* Pausa COOPERATIVA de MenuTask -- NUNCA usar osThreadSuspend(s_menuTaskHandle)
 * desde otra tarea directamente. Si MenuTask esta a mitad de una transaccion
 * I2C (con I2C1Bus_Lock() tomado) justo cuando la suspenden de golpe desde
 * afuera, se queda congelada SIN soltar el mutex -- cualquier otra tarea que
 * despues necesite I2C1 (ExerciseTask dibujando, LuzMuxTask leyendo) se
 * queda esperando ese mutex para siempre. Confirmado en pruebas (7-sep-2026):
 * un $RUN llegando a media escritura del OLED congelaba todo el sistema.
 * En vez de eso, se le PIDE que se suspenda sola en el punto seguro de su
 * propio loop (nunca a medio mutex). */
static volatile bool s_menuTask_pausar  = false;
static volatile bool s_menuTask_pausada = false;

/**
 * @brief  Pide que MenuTask se pause y espera (con timeout) su confirmacion.
 * @return true si confirmo la pausa a tiempo, false si se agoto el timeout
 *         (se sigue de todos modos -- ver nota de uso en cada caller).
 */
static bool MenuTask_PausarYEsperar(uint32_t timeout_ms) {
    s_menuTask_pausar = true;
    uint32_t start = HAL_GetTick();
    while (!s_menuTask_pausada) {
        if ((HAL_GetTick() - start) > timeout_ms) {
            return false;
        }
        osDelay(2U);
    }
    return true;
}

/**
 * @brief  Reanuda MenuTask (previamente pausada con MenuTask_PausarYEsperar).
 */
static void MenuTask_Reanudar(void) {
    s_menuTask_pausar = false;
    osThreadResume(s_menuTaskHandle);
}

/**
 * @brief  Poll + update del menu, sin bloqueos, cada MENU_TASK_PERIOD_MS.
 */
static void MenuTask(void *argument) {
    (void)argument;

    /* Reporte de heap libre de FreeRTOS, ya con el scheduler corriendo --
     * util para dimensionar configTOTAL_HEAP_SIZE (FreeRTOSConfig.h) con
     * margen real en vez de adivinar. NUNCA mover esto a antes de
     * osKernelStart() (ver nota en Tareas_CrearTareas). */
    Log_Printf("RTOS", "Heap libre tras crear tareas: %u bytes (de %u)",
               (unsigned)xPortGetFreeHeapSize(), (unsigned)configTOTAL_HEAP_SIZE);

    for (;;) {
        if (s_menuTask_pausar) {
            s_menuTask_pausada = true;
            osThreadSuspend(s_menuTaskHandle);  /* se suspende A SI MISMA */
            s_menuTask_pausada = false;         /* al reanudar, limpia */
            continue;
        }

        Menu_Poll(&hmenu);
        Menu_Update(&hmenu);
        gatillo_log_si_pendiente();
        osDelay(MENU_TASK_PERIOD_MS);
    }
}

/* ===========================================================================
 *  LuzMuxTask -- ajusta la resistencia del driver de potencia del laser
 *  (Mux_Laser, CD4051B) segun la luz ambiental leida por el TSL2571.
 * ===========================================================================
 */

#define LUZ_MUX_TASK_PERIOD_MS   10000U

/* Resistencia real por canal, segun medicion en la tarjeta -- NO coincide
 * con el comentario generico de Multiplexor_CD4051B.h (ese es del proyecto
 * de referencia). MUX_CHANNEL_3 deberia ser 45k pero quedo soldada una de
 * 810k por error de fabricacion (ver Pendientes.md); se reutiliza como el
 * escalon de menor potencia disponible en la tarjeta (ver s_ambiente_rango). */
typedef struct {
    mux_channel_t channel;
    uint32_t      resistencia_ohm;
} MuxLuzEntry_t;

static osThreadId_t s_luzMuxTaskHandle;
static const osThreadAttr_t s_luzMuxTask_attr = {
    .name       = "LuzMuxTask",
    .stack_size = 512U * 4U,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* ===========================================================================
 *  AmbienteMux -- el usuario elige el ambiente a mano (pantalla de Ejercicio,
 *  "Modo"), pero cada ambiente ya no es UN canal fijo: es un RANGO acotado
 *  de 2-4 canales candidatos (los que tiene sentido usar en ese contexto)
 *  + una regla para moverse entre ellos, que LuzMuxTask reevalua cada
 *  LUZ_MUX_TASK_PERIOD_MS segun lo que lea el TSL2571 en ese momento --
 *  nunca sale del rango del ambiente activo, asi no compite con la eleccion
 *  manual, solo la afina (30-nov-2026).
 *
 *  AMBIENTE_INT_OSCURO es el unico con un punto real CONFIRMADO en hardware
 *  (< 40 lux -> MUX_CHANNEL_3 = 810k, soldada por error de fabricacion, ver
 *  Pendientes.md); el resto de rangos/umbrales son un punto de partida,
 *  pendiente de afinar con pruebas de alcance/rebote por ambiente.
 * ===========================================================================
 */

#define AMBIENTE_RANGO_MAX   4U

typedef struct {
    MuxLuzEntry_t candidatos[AMBIENTE_RANGO_MAX];  /**< De mas a menos potencia */
    uint8_t       count;                            /**< Candidatos usados (2-4) */
    float         umbrales[AMBIENTE_RANGO_MAX - 1U]; /**< count-1 cortes de lux, descendentes */
    bool          usa_saturacion;                   /**< true: decide por ch0_sat/ch1_sat, ignora umbrales */
} AmbienteRango_t;

static const AmbienteRango_t s_ambiente_rango[AMBIENTE_TOTAL] = {
    [AMBIENTE_EXT_SOLEADO] = {
        .candidatos      = { { MUX_CHANNEL_7, 10000U }, { MUX_CHANNEL_6, 15000U } },
        .count           = 2U,
        .usa_saturacion  = true,
    },
    [AMBIENTE_EXT_NUBLADO] = {
        .candidatos      = { { MUX_CHANNEL_7, 10000U }, { MUX_CHANNEL_6, 15000U }, { MUX_CHANNEL_5, 20000U } },
        .count           = 3U,
        .umbrales        = { 4000.0f, 1000.0f },
        .usa_saturacion  = false,
    },
    [AMBIENTE_EXT_OSCURO] = {
        .candidatos      = { { MUX_CHANNEL_5, 20000U }, { MUX_CHANNEL_4, 30000U }, { MUX_CHANNEL_2, 51000U }, { MUX_CHANNEL_1, 100000U } },
        .count           = 4U,
        .umbrales        = { 800.0f, 250.0f, 60.0f },
        .usa_saturacion  = false,
    },
    [AMBIENTE_INT_BLANCO] = {
        .candidatos      = { { MUX_CHANNEL_4, 30000U }, { MUX_CHANNEL_2, 51000U }, { MUX_CHANNEL_1, 100000U } },
        .count           = 3U,
        .umbrales        = { 400.0f, 80.0f },
        .usa_saturacion  = false,
    },
    [AMBIENTE_INT_OSCURO] = {
        .candidatos      = { { MUX_CHANNEL_1, 100000U }, { MUX_CHANNEL_0, 150000U }, { MUX_CHANNEL_3, 810000U } },
        .count           = 3U,
        .umbrales        = { 120.0f, 40.0f },  /* 40 = el corte CONFIRMADO, no mover sin volver a medir */
        .usa_saturacion  = false,
    },
};

static const char *s_ambiente_nombre_corto[AMBIENTE_TOTAL] = {
    [AMBIENTE_EXT_SOLEADO] = "Ext.Sol",
    [AMBIENTE_EXT_NUBLADO] = "Ext.Nub",
    [AMBIENTE_EXT_OSCURO]  = "Ext.Osc",
    [AMBIENTE_INT_BLANCO]  = "Int.Bco",
    [AMBIENTE_INT_OSCURO]  = "Int.Osc",
};

static const char *s_ambiente_nombre_largo[AMBIENTE_TOTAL] = {
    [AMBIENTE_EXT_SOLEADO] = "Ext Soleado",
    [AMBIENTE_EXT_NUBLADO] = "Ext Nublado",
    [AMBIENTE_EXT_OSCURO]  = "Ext Oscuro",
    [AMBIENTE_INT_BLANCO]  = "Int Blanco",
    [AMBIENTE_INT_OSCURO]  = "Int Oscuro",
};

static AmbienteModo_e s_ambiente_actual = AMBIENTE_INT_BLANCO;

/**
 * @brief  Aplica un candidato concreto del rango al Mux_Laser y lo loguea.
 */
static void Ambiente_AplicarCanal(const MuxLuzEntry_t *entry) {
    MUX_SelectChannel(&Mux_Laser, entry->channel);
    Log_Printf("AMBIENTE", "canal=%u R=%luOhm",
               (unsigned)entry->channel, (unsigned long)entry->resistencia_ohm);
}

/**
 * @brief  Reevalua el canal dentro del rango del ambiente ACTIVO (no lo
 *         cambia) segun saturacion/lux reales -- llamada por LuzMuxTask
 *         cada LUZ_MUX_TASK_PERIOD_MS.
 */
static void Ambiente_AutoAjustar(bool ch0_sat, bool ch1_sat, float lux) {
    const AmbienteRango_t *r = &s_ambiente_rango[s_ambiente_actual];
    uint8_t idx = (uint8_t)(r->count - 1U);  /* default: el mas debil */

    if (r->usa_saturacion) {
        idx = (ch0_sat || ch1_sat) ? 0U : 1U;
    } else {
        for (uint8_t i = 0U; i < (uint8_t)(r->count - 1U); i++) {
            if (lux >= r->umbrales[i]) { idx = i; break; }
        }
    }

    Ambiente_AplicarCanal(&r->candidatos[idx]);
}

void AmbienteMux_SetModo(AmbienteModo_e modo) {
    if (modo >= AMBIENTE_TOTAL) { return; }

    s_ambiente_actual = modo;
    Log_Printf("AMBIENTE", "Ambiente -> %s (rango de %u canales)",
               s_ambiente_nombre_largo[modo], (unsigned)s_ambiente_rango[modo].count);

    /* Arranca en el candidato mas fuerte del rango -- LuzMuxTask lo afina
     * en su siguiente vuelta (<= LUZ_MUX_TASK_PERIOD_MS) con lux real. */
    Ambiente_AplicarCanal(&s_ambiente_rango[modo].candidatos[0]);
}

AmbienteModo_e AmbienteMux_GetModoActual(void) {
    return s_ambiente_actual;
}

const char *AmbienteMux_GetNombreCorto(AmbienteModo_e modo) {
    return (modo < AMBIENTE_TOTAL) ? s_ambiente_nombre_corto[modo] : "?";
}

const char *AmbienteMux_GetNombreLargo(AmbienteModo_e modo) {
    return (modo < AMBIENTE_TOTAL) ? s_ambiente_nombre_largo[modo] : "?";
}

/**
 * @brief  Lee la bateria y el lux (TSL2571) cada LUZ_MUX_TASK_PERIOD_MS, y
 *         afina el canal del Mux_Laser dentro del rango del ambiente activo
 *         (ver Ambiente_AutoAjustar arriba). Bloqueante con osDelay, sin
 *         prisa. El ambiente en si (que rango usar) solo lo cambia el
 *         usuario desde el menu "Modo" -- esta tarea nunca sale de ese
 *         rango, solo decide el candidato dentro de el.
 */
static void LuzMuxTask(void *argument) {
    (void)argument;

    for (;;) {
        /* Bateria: sin modulo conectado (banco de pruebas) is_ready sale en
         * 0 y se deja g_exercise_data.lvBatery como estaba (100 por defecto,
         * ver Inicializacion.c) en vez de pisarlo con basura. */
        BatGauge_Update(&Bateria);
        if (Bateria.is_ready) {
            g_exercise_data.lvBatery = (uint8_t)Bateria.soc_pct;
            Log_Printf("MUXLUZ", "Bateria=%u%%", (unsigned)Bateria.soc_pct);
        }

        float lux = 0.0f;
        TSL2571_RawData_t raw = {0};
        if (TSL2571_ReadLux(&SensorLuz, 1U, 50U, &lux, &raw) == HAL_OK) {
            const uint16_t maxCnt = TSL2571_MaxCount(SensorLuz.atime);
            bool ch0_sat = raw.ch0 >= (maxCnt - 2U);
            bool ch1_sat = raw.ch1 >= (maxCnt - 2U);

            Log_Printf("MUXLUZ", "CH0=%u CH1=%u Lux=%.1f (ambiente activo: %s)",
                       raw.ch0, raw.ch1, lux,
                       AmbienteMux_GetNombreCorto(AmbienteMux_GetModoActual()));

            Ambiente_AutoAjustar(ch0_sat, ch1_sat, lux);
        } else {
            Log_Print("MUXLUZ", "Error leyendo TSL2571");
        }

        osDelay(LUZ_MUX_TASK_PERIOD_MS);
    }
}

/* ===========================================================================
 *  ExerciseTask -- cuenta regresiva, alterna pantallas y controla el
 *  temporizador general del modo Ejercicio. Arrancada/reanudada por
 *  BluetoothTask al recibir $RUN\r; se suspende a si misma al terminar.
 * ===========================================================================
 */

#define EXERCISE_TASK_LOOP_MS       150U
#define EXERCISE_PANTALLA_MS        5000U
#define EXERCISE_REFRESH_STATS_MS   1000U

/* g_exercise_data.tiempo esta en MINUTOS (confirmado 14-sep-2026, antes se
 * trataba como segundos mientras se probaba en banco). tiempo == 0 significa
 * tiempo ILIMITADO -- ver el chequeo explicito mas abajo, antes de comparar
 * contra duracion_ms. En ese caso la unica forma de terminar el ejercicio es
 * via $DSCON o un $END_WIN/$END_LOSE/$END_DRAW/$END_STOP de la MASTER
 * (Sensores manda el fin, nunca por temporizador). */
#define EXERCISE_TIEMPO_MULTIPLICADOR_MS   60000U

static osThreadId_t s_exerciseTaskHandle = NULL;
static const osThreadAttr_t s_exerciseTask_attr = {
    .name       = "ExerciseTask",
    .stack_size = 512U * 4U,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* Declarada aqui (definida mas abajo, junto a ApuntadorUpdateTask) para que
 * Tareas_IniciarEjercicio() la pueda reanudar. */
static osThreadId_t s_apuntadorUpdateTaskHandle;

/* Idem -- BluetoothTask necesita bajarla al ver el ACK correspondiente, y
 * esta arriba de la seccion de ApuntadorUpdateTask en el archivo.
 *
 * Enum GENERICO para "que ACK estamos esperando" -- un solo valor pendiente
 * a la vez en todo el sistema (no soporta esperar dos acks distintos al
 * mismo tiempo desde dos tareas distintas; hoy no hace falta porque los
 * envios son secuenciales). Agregar un caso nuevo (ej. ACK_END) es solo
 * sumar un valor aqui + su rama en BluetoothTask. */
typedef enum {
    ACK_NINGUNO = 0,  /* nada pendiente */
    ACK_A_AP,         /* esperando $ACKA_AP -- ApuntadorUpdateTask */
} AckEstado_e;

/* La pone quien mande el mensaje que necesita ACK; la baja BluetoothTask
 * al ver la respuesta correspondiente (mismo patron que s_dscon_en_ejercicio). */
static volatile AckEstado_e s_ack_pendiente = ACK_NINGUNO;

/* true mientras ExerciseTask esta corriendo un ejercicio; BluetoothTask lo
 * consulta para saber como reaccionar a un $DSCON. */
static volatile bool s_ejercicio_activo = false;

/* BluetoothTask la pone en true si llega $DSCON mientras s_ejercicio_activo;
 * ExerciseTask la revisa en cada vuelta de su loop corto y aborta. */
static volatile bool s_dscon_en_ejercicio = false;

/* Comandos de la MASTER (Sensores) sobre el fin/resultado del juego, protocolo
 * nuevo (14-oct-2026, ver Pendientes.md) -- $END_S/$END_M quedaron obsoletos.
 * BluetoothTask la pone al recibir cualquiera de estos; ExerciseTask la lee
 * y la regresa a NONE al consumirla (un solo pendiente a la vez, igual que
 * s_ack_pendiente -- los envios de la MASTER son secuenciales). */
typedef enum {
    MASTER_CMD_NONE = 0,
    MASTER_CMD_DEAD,            /* $DEAD -- este jugador se quedo sin vidas, el juego sigue para los demas */
    MASTER_CMD_TIME_UP,         /* $TIME_UP -- se acabo el tiempo, esperando resultados */
    MASTER_CMD_END_WIN,         /* $END_WIN */
    MASTER_CMD_END_LOSE,        /* $END_LOSE */
    MASTER_CMD_END_DRAW,        /* $END_DRAW */
    MASTER_CMD_END_STOP,        /* $END_STOP -- detenido a mano */
    MASTER_CMD_ERROR_TIME_UP,   /* $ERROR_TIME_UP -- respaldo de $TIME_UP: algo fallo
                                  * del lado de la MASTER, salir (15-oct-2026) */
} MasterCmd_e;

static volatile MasterCmd_e s_master_cmd = MASTER_CMD_NONE;

/** @brief true si `cmd` es un resultado final (termina el ejercicio), a
 *         diferencia de DEAD/TIME_UP (el ejercicio sigue "activo" mientras
 *         se espera el resultado, ver ExerciseTask_EsperarResultado()). */
static inline bool MasterCmd_EsTerminal(MasterCmd_e cmd) {
    return (cmd == MASTER_CMD_END_WIN)  || (cmd == MASTER_CMD_END_LOSE) ||
           (cmd == MASTER_CMD_END_DRAW) || (cmd == MASTER_CMD_END_STOP) ||
           (cmd == MASTER_CMD_ERROR_TIME_UP);
}

/** @brief Motivo por el que ExerciseTask salio de su ciclo principal. */
typedef enum {
    EXFIN_NORMAL = 0,  /* tiempo agotado, fin normal (Mira manda $END_A) */
    EXFIN_DSCON,        /* $DSCON recibido */
    EXFIN_WIN,           /* $END_WIN recibido */
    EXFIN_LOSE,          /* $END_LOSE recibido */
    EXFIN_DRAW,          /* $END_DRAW recibido */
    EXFIN_STOP,          /* $END_STOP recibido, o $ERROR_TIME_UP (fallo de la MASTER) */
} ExercicioFinMotivo_e;

/**
 * @brief  Pantalla de espera tras $DEAD o $TIME_UP -- bloquea el gatillo y
 *         se queda aqui, SIN timeout local, hasta que llegue el $END_...
 *         final de la MASTER, un $DSCON, o (solo tras $TIME_UP) un
 *         $ERROR_TIME_UP -- el respaldo real para no quedarse atorado es
 *         ese mensaje explicito de la MASTER, no un timer local de Mira
 *         (decision 15-oct-2026: el temporizador de la MASTER puede no
 *         coincidir con cualquier numero fijo que pusieramos aqui).
 * @note   Revisa al ritmo normal del Ejercicio (EXERCISE_TASK_LOOP_MS) --
 *         NO espaciar este chequeo (ej. a 30s) aunque la espera en si pueda
 *         ser larga: revisar s_master_cmd es practicamente gratis, y
 *         espaciarlo solo retrasa la reaccion real al $END_... cuando por
 *         fin llega (confirmado con hardware real, 15-oct-2026 -- con 30s
 *         de por medio, $END_STOP tardaba hasta 30s en registrarse aunque
 *         BluetoothTask ya lo hubiera contestado al instante).
 */
static ExercicioFinMotivo_e ExerciseTask_EsperarResultado(const char *linea1, const char *linea2) {
    ejercicio_disparo_habilitado = false;

    ssd1306_clearDisplay();
    ssd1306_setTextSize(1U);
    ssd1306_setTextColor(WHITE);
    ssd1306_printCentered(linea1, 6, &Font5x7);
    if (linea2 != NULL) {
        ssd1306_printCentered(linea2, 18, &Font5x7);
    }
    ssd1306_display();

    for (;;) {
        osDelay(EXERCISE_TASK_LOOP_MS);
        gatillo_log_si_pendiente();

        if (s_dscon_en_ejercicio) { return EXFIN_DSCON; }

        switch (s_master_cmd) {
            case MASTER_CMD_END_WIN:  s_master_cmd = MASTER_CMD_NONE; return EXFIN_WIN;
            case MASTER_CMD_END_LOSE: s_master_cmd = MASTER_CMD_NONE; return EXFIN_LOSE;
            case MASTER_CMD_END_DRAW: s_master_cmd = MASTER_CMD_NONE; return EXFIN_DRAW;
            case MASTER_CMD_END_STOP: s_master_cmd = MASTER_CMD_NONE; return EXFIN_STOP;
            case MASTER_CMD_ERROR_TIME_UP:
                s_master_cmd = MASTER_CMD_NONE;
                Log_Print("EJERCICIO", "ERROR_TIME_UP recibido -- fallo del lado de la MASTER, saliendo");
                return EXFIN_STOP;
            default: break;  /* NONE, o DEAD/TIME_UP repetido -- se ignora, seguimos esperando */
        }
    }
}

/**
 * @brief  Revisa s_master_cmd; si hay algo pendiente, lo consume y resuelve
 *         el motivo de fin correspondiente (bloqueante si es DEAD/TIME_UP,
 *         ver ExerciseTask_EsperarResultado()).
 * @return true si se resolvio un motivo (el caller debe hacer `break`).
 */
static bool ExerciseTask_ProcesarMasterCmd(ExercicioFinMotivo_e *motivo) {
    MasterCmd_e cmd = s_master_cmd;
    if (cmd == MASTER_CMD_NONE) { return false; }
    s_master_cmd = MASTER_CMD_NONE;

    switch (cmd) {
        case MASTER_CMD_DEAD:
            SecuenciasLED_Muerte();
            *motivo = ExerciseTask_EsperarResultado("HAS MUERTO", "X  X");
            break;
        case MASTER_CMD_TIME_UP:
            *motivo = ExerciseTask_EsperarResultado("ESPERANDO", "RESULTADOS");
            break;
        case MASTER_CMD_END_WIN:  *motivo = EXFIN_WIN;  break;
        case MASTER_CMD_END_LOSE: *motivo = EXFIN_LOSE; break;
        case MASTER_CMD_END_DRAW: *motivo = EXFIN_DRAW; break;
        case MASTER_CMD_END_STOP: *motivo = EXFIN_STOP; break;
        case MASTER_CMD_ERROR_TIME_UP:
            Log_Print("EJERCICIO", "ERROR_TIME_UP recibido -- fallo del lado de la MASTER, saliendo");
            *motivo = EXFIN_STOP;
            break;
        default: return false;
    }
    return true;
}

static void ExerciseTask(void *argument) {
    (void)argument;

    for (;;) {
        if (g_exercise_data.tiempo == 0U) {
            Log_Print("EJERCICIO", "Inicio -- tiempo ILIMITADO (tiempo=0)");
        } else {
            Log_Printf("EJERCICIO", "Inicio -- duracion %lu min",
                       (unsigned long)g_exercise_data.tiempo);
        }

        /* ---- Cuenta regresiva 10..1 ---- */
        ExercicioFinMotivo_e motivo = EXFIN_NORMAL;
        for (uint8_t n = 10U; n >= 1U; n--) {
            gatillo_log_si_pendiente();
            if (s_dscon_en_ejercicio) { motivo = EXFIN_DSCON; break; }
            if (ExerciseTask_ProcesarMasterCmd(&motivo)) { break; }

            char buf[5];
            snprintf(buf, sizeof(buf), "%u", n);

            ssd1306_clearDisplay();
            ssd1306_setTextSize(2U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered(buf, 8, &Font5x7);
            ssd1306_display();

            HAL_Delay(1000U);
        }

        if (motivo == EXFIN_NORMAL) {
            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("!INICIA!", 12, &Font5x7);
            ssd1306_display();
            HAL_Delay(1000U);

            /* Recien aqui se puede disparar de verdad -- antes de esto el
             * gatillo esta bloqueado (ver HAL_GPIO_EXTI_Callback). */
            ejercicio_disparo_habilitado = true;

            /* ---- Ciclo principal: alterna pantallas cada 10s, revisa
             * tiempo total y DSCON en cada vuelta corta del loop. ---- */
            Log_Print("EJERCICIO", "Cuenta regresiva terminada, arrancando");

            uint32_t duracion_ms = g_exercise_data.tiempo * EXERCISE_TIEMPO_MULTIPLICADOR_MS;
            uint32_t tick_inicio_ejercicio = HAL_GetTick();
            uint32_t tick_inicio_pantalla  = HAL_GetTick();
            uint32_t tick_refresh_stats    = HAL_GetTick();
            bool     pantalla_stats        = true;

            Exercise_DrawStatsPage();

            for (;;) {
                osDelay(EXERCISE_TASK_LOOP_MS);

                gatillo_log_si_pendiente();

                if (gatillo_sin_balas_si_pendiente()) {
                    /* El aviso bloqueo ~2s y ya redibujo la pantalla de
                     * stats -- reinicia los ticks de pantalla para no
                     * alternar de inmediato encima de lo que acabamos de
                     * mostrar. */
                    pantalla_stats       = true;
                    tick_inicio_pantalla = HAL_GetTick();
                    tick_refresh_stats   = HAL_GetTick();
                }

                if (s_dscon_en_ejercicio) { motivo = EXFIN_DSCON; break; }
                if (ExerciseTask_ProcesarMasterCmd(&motivo)) { break; }

                /* tiempo == 0 -> duracion_ms == 0 -> ilimitado, nunca
                 * termina por temporizador (solo por $DSCON o un comando de
                 * la MASTER, ya revisados arriba). */
                if ((duracion_ms != 0U) &&
                    ((HAL_GetTick() - tick_inicio_ejercicio) >= duracion_ms)) {
                    break;  /* fin normal, tiempo agotado */
                }

                /* Sin balas (ammo==0): la pantalla se queda fija en stats
                 * (balas/vidas/bateria) -- ya no alterna con equipo/jugador,
                 * pero sigue refrescando la bateria cada 1s (25-nov-2026). */
                if (g_exercise_data.ammo == 0U) {
                    if (!pantalla_stats) {
                        pantalla_stats = true;
                        Exercise_DrawStatsPage();
                    }
                    if ((HAL_GetTick() - tick_refresh_stats) >= EXERCISE_REFRESH_STATS_MS) {
                        tick_refresh_stats = HAL_GetTick();
                        Exercise_DrawStatsPage();
                    }
                } else if ((HAL_GetTick() - tick_inicio_pantalla) >= EXERCISE_PANTALLA_MS) {
                    tick_inicio_pantalla = HAL_GetTick();
                    pantalla_stats = !pantalla_stats;
                    if (pantalla_stats) {
                        Exercise_DrawStatsPage();
                        tick_refresh_stats = HAL_GetTick();
                    } else {
                        Exercise_DrawTeamPage();
                    }
                } else if (pantalla_stats &&
                           (HAL_GetTick() - tick_refresh_stats) >= EXERCISE_REFRESH_STATS_MS) {
                    /* Refresca balas/vidas/bateria cada 1s mientras esta
                     * visible -- las balas cambian con cada disparo del
                     * gatillo (ISR), y la pantalla de equipo/jugador no lo
                     * necesita porque esos datos nunca cambian en vivo. */
                    tick_refresh_stats = HAL_GetTick();
                    Exercise_DrawStatsPage();
                }
            }
        }

        /* ---- Fin del ejercicio ---- */
        ejercicio_disparo_habilitado = false;

        if (motivo == EXFIN_DSCON) {
            Log_Print("EJERCICIO", "Terminado -- $DSCON recibido");

            /* Limpiar el estado "conectado" de la pantalla de Bluetooth --
             * si no, al volver al menu queda guardada la sesion vieja (ve
             * "Id:.../Salir" en vez de "Anunciar"), sin forma de volver a
             * conectar sin reiniciar la tarjeta (15-oct-2026). Mismo
             * reset que hace Menu_HandleDisconnect() para el $DSCON que
             * llega fuera de un ejercicio. */
            Screen_Bluetooth_ResetLink();
            hmenu.bt_connected = false;

            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("Bluetooth",  6, &Font5x7);
            ssd1306_printCentered("Desconect.", 18, &Font5x7);
            ssd1306_display();

            SecuenciasLED_FinPorDesconexion();
        } else if (motivo == EXFIN_WIN) {
            Log_Print("EJERCICIO", "Terminado -- $END_WIN recibido");

            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("GANASTE", 12, &Font5x7);
            ssd1306_display();

            SecuenciasLED_FinGanaste();
        } else if (motivo == EXFIN_LOSE) {
            Log_Print("EJERCICIO", "Terminado -- $END_LOSE recibido");

            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("PERDISTE", 12, &Font5x7);
            ssd1306_display();

            SecuenciasLED_FinPerdiste();
        } else if (motivo == EXFIN_DRAW) {
            Log_Print("EJERCICIO", "Terminado -- $END_DRAW recibido");

            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("EMPATE", 12, &Font5x7);
            ssd1306_display();

            SecuenciasLED_FinEmpate();
        } else if (motivo == EXFIN_STOP) {
            Log_Print("EJERCICIO", "Terminado -- $END_STOP o $ERROR_TIME_UP recibido");

            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("TERMINADO", 12, &Font5x7);
            ssd1306_display();

            SecuenciasLED_FinDetenido();
        } else {
            Log_Print("EJERCICIO", "Terminado -- tiempo agotado");

            /* Solo tiene caso mandarlo aqui -- si abortamos por $DSCON o por
             * un $END_... de la MASTER ya no hay a quien avisarle (o ya nos
             * avisaron ellos). */
            static const uint8_t end_msg[] = "$END_A\r";
            Bt_Transmit(&Bluetooth, end_msg, sizeof(end_msg) - 1U);
            Log_Print("EJERCICIO", "END_A enviado por Bluetooth");

            ssd1306_clearDisplay();
            ssd1306_setTextSize(1U);
            ssd1306_setTextColor(WHITE);
            ssd1306_printCentered("EJERCICIO",  6, &Font5x7);
            ssd1306_printCentered("FINALIZADO", 18, &Font5x7);
            ssd1306_display();

            SecuenciasLED_FinEjercicio();
        }

        s_ejercicio_activo   = false;
        s_dscon_en_ejercicio = false;
        s_master_cmd         = MASTER_CMD_NONE;

        Menu_GoTo(&hmenu, SCREEN_MAIN_MENU);
        MenuTask_Reanudar();

        osThreadSuspend(s_exerciseTaskHandle);
        /* Al reanudar (osThreadResume desde BluetoothTask con el siguiente
         * $RUN), la ejecucion continua justo aqui y el for(;;) externo
         * vuelve a arrancar un ejercicio nuevo desde cero. */
    }
}

/**
 * @brief  Reanuda ExerciseTask (ya creada y suspendida desde Tareas_CrearTareas)
 *         y suspende MenuTask.
 * @note   Llamada por BluetoothTask al recibir $RUN\r, solo si no hay ya
 *         un ejercicio activo.
 */
static void Tareas_IniciarEjercicio(void) {
    s_ejercicio_activo           = true;
    s_dscon_en_ejercicio         = false;
    s_master_cmd                 = MASTER_CMD_NONE;
    ejercicio_disparo_habilitado = false;  /* se prende al terminar la cuenta */

    /* Pausa MenuTask de forma segura (nunca a medio mutex I2C) ANTES de
     * tocar hmenu -- asi tambien evitamos que MenuTask lea hmenu.screen a
     * medias mientras lo estamos cambiando desde esta tarea. */
    (void)MenuTask_PausarYEsperar(100U);

    /* El gatillo (HAL_GPIO_EXTI_Callback, Transmision_Laser_IR.c) solo
     * dispara si hmenu.screen == SCREEN_EXERCISE -- forzarlo aqui, ya que
     * ExerciseTask toma control de la pantalla sin pasar por Menu_GoTo(). */
    hmenu.screen = SCREEN_EXERCISE;

    /* Por si el $RUN llega justo mientras estabamos parados en Calibrar
     * (MenuTask se pauso ahi mismo, sin pasar por el OnButton que
     * normalmente lo apaga) -- sin esto, el gatillo seguiria mandando
     * calibracion sin descontar balas durante todo el ejercicio real. */
    laser_calibration_mode = false;

    osThreadResume(s_exerciseTaskHandle);
    osThreadResume(s_apuntadorUpdateTaskHandle);
}

/* ===========================================================================
 *  BluetoothTask -- vigila $DSCON, $DEAD, $TIME_UP, $ERROR_TIME_UP, $END_WIN,
 *  $END_LOSE, $END_DRAW, $END_STOP, $RUN, $CONF<datos> y $A_SN<vidas> de forma global
 *  (cualquier pantalla, incluso con MenuTask suspendida durante el
 *  Ejercicio) y responde su ACK correspondiente
 *  (menos $A_SN, que es solo informativo). El resto de mensajes ($ACKCON,
 *  $NoCON) se dejan intactos para que Menu_Bluetooth.c los
 *  siga consumiendo igual que antes.
 * ===========================================================================
 */

#define BT_TASK_PERIOD_MS   20U

static osThreadId_t s_btTaskHandle;
static const osThreadAttr_t s_btTask_attr = {
    .name       = "BluetoothTask",
    .stack_size = 512U * 4U,
    .priority   = (osPriority_t)osPriorityNormal,
};

static void bt_task_send_ack(const char *ack) {
    Bt_Transmit(&Bluetooth, (const uint8_t *)ack, (uint16_t)strlen(ack));
}

static void BluetoothTask(void *argument) {
    (void)argument;

    for (;;) {
        if (Bluetooth.rx_ready) {
            if (Bluetooth.rx_count >= 5U &&
                strncmp((char *)Bluetooth.rx_buffer, "DSCON", 5U) == 0) {

                Log_Print("BT-TASK", "DSCON recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKDSCON\r");

                if (s_ejercicio_activo) {
                    s_dscon_en_ejercicio = true;  /* ExerciseTask reacciona */
                } else {
                    /* MenuTask sigue viva aqui -- se pausa de forma segura
                     * (nunca a medio mutex I2C) para que ella y BluetoothTask
                     * no toquen el OLED al mismo tiempo (Menu_HandleDisconnect
                     * es bloqueante, ~3s). */
                    (void)MenuTask_PausarYEsperar(100U);
                    Menu_HandleDisconnect(&hmenu);
                    MenuTask_Reanudar();
                }

            } else if (Bluetooth.rx_count >= 4U &&
                       strncmp((char *)Bluetooth.rx_buffer, "DEAD", 4U) == 0) {

                /* $DEAD -- este jugador se quedo sin vidas. El juego SIGUE
                 * para los demas -- NO termina el ejercicio, solo bloquea el
                 * gatillo y muestra "HAS MUERTO" (ver
                 * ExerciseTask_EsperarResultado()). Protocolo nuevo
                 * 14-oct-2026, reemplaza al $END_M obsoleto. */
                Log_Print("BT-TASK", "DEAD recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKDEAD\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_DEAD;
                }

            } else if (Bluetooth.rx_count >= 7U &&
                       strncmp((char *)Bluetooth.rx_buffer, "TIME_UP", 7U) == 0) {

                /* $TIME_UP -- se acabo el tiempo, esperando resultados.
                 * Igual que $DEAD: bloquea el gatillo, NO termina el
                 * ejercicio todavia (espera el $END_... final). */
                Log_Print("BT-TASK", "TIME_UP recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKTIME_UP\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_TIME_UP;
                }

            } else if (Bluetooth.rx_count >= 13U &&
                       strncmp((char *)Bluetooth.rx_buffer, "ERROR_TIME_UP", 13U) == 0) {

                /* $ERROR_TIME_UP -- respaldo de $TIME_UP: la MASTER avisa
                 * que algo fallo de su lado (su propio temporizador se le
                 * agoto sin resolver el resultado). Salimos del ejercicio,
                 * sin quedarnos esperando (15-oct-2026). */
                Log_Print("BT-TASK", "ERROR_TIME_UP recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKERROR_TIME_UP\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_ERROR_TIME_UP;
                }

            } else if (Bluetooth.rx_count >= 7U &&
                       strncmp((char *)Bluetooth.rx_buffer, "END_WIN", 7U) == 0) {

                Log_Print("BT-TASK", "END_WIN recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKEND_WIN\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_END_WIN;
                }

            } else if (Bluetooth.rx_count >= 8U &&
                       strncmp((char *)Bluetooth.rx_buffer, "END_LOSE", 8U) == 0) {

                Log_Print("BT-TASK", "END_LOSE recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKEND_LOSE\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_END_LOSE;
                }

            } else if (Bluetooth.rx_count >= 8U &&
                       strncmp((char *)Bluetooth.rx_buffer, "END_DRAW", 8U) == 0) {

                Log_Print("BT-TASK", "END_DRAW recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKEND_DRAW\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_END_DRAW;
                }

            } else if (Bluetooth.rx_count >= 8U &&
                       strncmp((char *)Bluetooth.rx_buffer, "END_STOP", 8U) == 0) {

                /* $END_STOP -- detenido a mano (reemplaza al $END_S obsoleto). */
                Log_Print("BT-TASK", "END_STOP recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKEND_STOP\r");

                if (s_ejercicio_activo) {
                    s_master_cmd = MASTER_CMD_END_STOP;
                }

            } else if (Bluetooth.rx_count >= 3U &&
                       strncmp((char *)Bluetooth.rx_buffer, "RUN", 3U) == 0) {

                Log_Print("BT-TASK", "RUN recibido");
                Bt_ResetRx(&Bluetooth);
                bt_task_send_ack("$ACKRUN\r");

                if (!s_ejercicio_activo) {
                    Tareas_IniciarEjercicio();
                } else {
                    Log_Print("BT-TASK", "RUN ignorado -- ejercicio ya activo");
                }

            } else if (Bluetooth.rx_count >= 7U &&
                       strncmp((char *)Bluetooth.rx_buffer, "ACKA_AP", 7U) == 0) {

                Bt_ResetRx(&Bluetooth);
                if (s_ack_pendiente == ACK_A_AP) {
                    s_ack_pendiente = ACK_NINGUNO;
                }
                /* No se manda ACK de vuelta -- este mensaje YA ES un ACK,
                 * ApuntadorUpdateTask lo esta esperando (ver mas abajo). */

            } else if (Bluetooth.rx_count >= 4U &&
                       strncmp((char *)Bluetooth.rx_buffer, "CONF", 4U) == 0) {

                /* $CONF<datos> -- handshake de datos de ejercicio. Vigilado
                 * de forma GLOBAL (no solo dentro de la pantalla de
                 * Bluetooth, BT_ESPERANDO) para que una reconexion BLE
                 * espontanea funcione: Sensores siempre repite el handshake
                 * completo (READY->CONF->ACKCONF) tras reconectar, y Mira
                 * debe aceptarlo sin importar en que pantalla este parada
                 * (14-sep-2026, antes solo se aceptaba dentro de BT_ESPERANDO,
                 * quedaba "fantasma" si Mira ya no estaba ahi). */
                bool conf_ok = Bt_ParseExerciseData((char *)&Bluetooth.rx_buffer[4], &g_exercise_data);
                Bt_ResetRx(&Bluetooth);

                if (conf_ok) {
                    Inicializacion_PrintExerciseData();
                    bt_task_send_ack("$ACKCONF\r");
                    Screen_Bluetooth_SetLinked(true);
                    Log_Print("BT-TASK", "CONF recibido y parseado -- conectado");
                } else {
                    Screen_Bluetooth_NotifyConfError();
                    Log_Print("BT-TASK", "CONF recibido pero fallo el parseo");
                }

            } else if (Bluetooth.rx_count >= 4U &&
                       strncmp((char *)Bluetooth.rx_buffer, "A_SN", 4U) == 0) {

                /* $A_SN<vidas> -- Sensores detecto un impacto real valido y
                 * nos manda las vidas actuales del jugador. Solo informativo,
                 * no se espera ni se manda ACK de vuelta. */
                uint8_t vidas = (uint8_t)strtoul((char *)&Bluetooth.rx_buffer[4], NULL, 10);
                g_exercise_data.lives = vidas;
                Log_Printf("BT-TASK", "A_SN recibido -- vidas=%u", (unsigned)vidas);
                Bt_ResetRx(&Bluetooth);
            }
            /* Agregar un caso nuevo de ACK (ej. $ACKEND) aqui mismo: otro
             * "else if" que revise s_ack_pendiente == ACK_END antes de
             * bajarla, mismo patron que arriba. */
            /* Cualquier otro mensaje ($ACKCON, $NoCON, $CONF<datos>) se deja
             * sin tocar -- lo consume Menu_Bluetooth.c como antes. */
        }

        osDelay(BT_TASK_PERIOD_MS);
    }
}

/* ===========================================================================
 *  ApuntadorUpdateTask -- manda a la otra tarjeta (Sensores) los datos que
 *  cambian de este lado: balas y % de bateria. Cada APUNTADOR_UPDATE_PERIOD_MS
 *  compara contra el ultimo valor mandado; si las balas cambiaron o la
 *  bateria se movio APUNTADOR_BATERIA_UMBRAL_PCT o mas (en cualquier
 *  direccion), manda $A_AP<balas>,<pct>\r y espera $ACKA_AP\r hasta
 *  A_AP_ACK_TIMEOUT_MS, con hasta A_AP_MAX_REINTENTOS reintentos (7-sep-2026).
 *  Si llega $DSCON a media espera, se aborta de inmediato -- sin conexion no
 *  hay a quien reintentarle. Si algo cambia mientras se espera un ACK, ese
 *  dato intermedio se pierde a proposito: el siguiente intento/ciclo manda
 *  siempre el valor MAS RECIENTE, nunca se encola nada.
 *  El giroscopio queda fuera del mensaje por ahora, se agrega despues si
 *  hace falta.
 *  Solo corre durante el modo Ejercicio -- nace suspendida, la reanuda
 *  Tareas_IniciarEjercicio() junto con ExerciseTask, y se auto-suspende en
 *  cuanto s_ejercicio_activo se apaga (mismo ciclo de vida que ExerciseTask).
 * ===========================================================================
 */

#define APUNTADOR_UPDATE_PERIOD_MS      200U
#define APUNTADOR_BATERIA_UMBRAL_PCT      2U
#define A_AP_ACK_TIMEOUT_MS             1500U
#define A_AP_ACK_POLL_MS                  50U
#define A_AP_MAX_REINTENTOS                2U  /* hasta 3 transmisiones totales */

/* AckEstado_e y s_ack_pendiente se declaran arriba, junto a
 * s_apuntadorUpdateTaskHandle, porque BluetoothTask (definida antes que
 * esta seccion en el archivo) tambien las necesita. */

static const osThreadAttr_t s_apuntadorUpdateTask_attr = {
    .name       = "ApuntadorUpdateTask",
    .stack_size = 512U * 4U,
    .priority   = (osPriority_t)osPriorityNormal,
};

/**
 * @brief  Manda $A_AP<balas>,<pct>\r con el valor MAS RECIENTE de
 *         g_exercise_data (se relee en cada intento, incluidos los
 *         reintentos) y espera su ACK, hasta A_AP_MAX_REINTENTOS veces.
 * @note   Bloqueante (~hasta 1.5s por intento). Se aborta de inmediato si
 *         llega $DSCON durante la espera.
 */
static void ApuntadorUpdateTask_EnviarConAck(void) {
    char msg[32];

    for (uint8_t intento = 0U; intento <= A_AP_MAX_REINTENTOS; intento++) {
        if (!s_ejercicio_activo || s_dscon_en_ejercicio ||
            MasterCmd_EsTerminal(s_master_cmd)) {
            /* El ejercicio ya termino (tiempo agotado) mientras estabamos
             * a media espera/reintento de un intento anterior -- no seguir
             * mandando/reintentando fuera de Ejercicio (ej. si el usuario
             * ya entro a Calibrar). */
            return;
        }

        uint16_t ammo_actual    = g_exercise_data.ammo;
        uint8_t  bateria_actual = g_exercise_data.lvBatery;

        int len = snprintf(msg, sizeof(msg), "$A_AP%u,%u\r",
                           (unsigned)ammo_actual, (unsigned)bateria_actual);
        if (len <= 0) { return; }

        s_ack_pendiente = ACK_A_AP;
        Bt_Transmit(&Bluetooth, (uint8_t *)msg, (uint16_t)len);
        Log_Printf("A_AP", "Enviado (intento %u/%u) -- balas=%u bateria=%u%%",
                  (unsigned)(intento + 1U), (unsigned)(A_AP_MAX_REINTENTOS + 1U),
                  (unsigned)ammo_actual, (unsigned)bateria_actual);

        uint32_t start = HAL_GetTick();
        while ((s_ack_pendiente == ACK_A_AP) &&
               ((HAL_GetTick() - start) < A_AP_ACK_TIMEOUT_MS)) {
            if (s_dscon_en_ejercicio) {
                Log_Print("A_AP", "Abortado -- DSCON en medio de la espera del ACK");
                return;
            }
            if (MasterCmd_EsTerminal(s_master_cmd)) {
                Log_Print("A_AP", "Abortado -- resultado final de la MASTER en medio de la espera del ACK");
                return;
            }
            if (!s_ejercicio_activo) {
                Log_Print("A_AP", "Abortado -- ejercicio termino en medio de la espera del ACK");
                return;
            }
            osDelay(A_AP_ACK_POLL_MS);
        }

        if (s_ack_pendiente == ACK_NINGUNO) {
            Log_Print("A_AP", "ACK recibido");
            return;
        }
    }

    Log_Print("A_AP", "Sin ACK tras agotar reintentos -- se sigue de todos modos");
}

static void ApuntadorUpdateTask(void *argument) {
    (void)argument;

    for (;;) {
        uint16_t ultimo_ammo    = g_exercise_data.ammo;
        uint8_t  ultima_bateria = g_exercise_data.lvBatery;
        bool     primera_vuelta = true;

        while (s_ejercicio_activo) {
            uint16_t ammo_actual    = g_exercise_data.ammo;
            uint8_t  bateria_actual = g_exercise_data.lvBatery;

            int16_t delta_bateria = (int16_t)bateria_actual - (int16_t)ultima_bateria;
            bool cambio_balas    = (ammo_actual != ultimo_ammo);
            bool cambio_bateria  = (delta_bateria >= (int16_t)APUNTADOR_BATERIA_UMBRAL_PCT) ||
                                   (delta_bateria <= -(int16_t)APUNTADOR_BATERIA_UMBRAL_PCT);

            if (ejercicio_disparo_habilitado &&
                (primera_vuelta || cambio_balas || cambio_bateria)) {
                ApuntadorUpdateTask_EnviarConAck();

                /* Se compara contra el valor MAS RECIENTE, llegue o no el
                 * ACK -- si fallo, el siguiente ciclo de 200ms ya no
                 * reintenta lo mismo para siempre, sigue con lo que haya
                 * cambiado de aqui en adelante. */
                ultimo_ammo    = g_exercise_data.ammo;
                ultima_bateria = g_exercise_data.lvBatery;
                primera_vuelta = false;
            }

            osDelay(APUNTADOR_UPDATE_PERIOD_MS);
        }

        osThreadSuspend(s_apuntadorUpdateTaskHandle);
        /* Al reanudar (Tareas_IniciarEjercicio, con el siguiente $RUN), el
         * for(;;) externo reinicia la comparacion desde cero. */
    }
}

/* ================================  API  =================================== */

void Tareas_InicializarMutex(void) {
    Log_InitQueue();
    I2C1Bus_InitMutex();
}

void Tareas_CrearTareas(void) {
    /* Log_Print/Log_Printf YA SON SEGUROS de llamar aqui dentro (7-sep-2026,
     * Logger migrado de mutex a cola -- encolar con timeout 0 nunca bloquea,
     * el mensaje simplemente espera en la cola hasta que LoggerTask arranque
     * con el scheduler). La regla dura vieja ("nunca loguear entre la
     * creacion del mutex y osKernelStart") sigue aplicando SOLO para
     * I2C1Bus_Lock() -- ese si sigue siendo mutex, ver I2C1_Bus.h. */
    s_loggerTaskHandle = osThreadNew(Log_Task, NULL, &s_loggerTask_attr);
    s_menuTaskHandle    = osThreadNew(MenuTask, NULL, &s_menuTask_attr);
    s_luzMuxTaskHandle  = osThreadNew(LuzMuxTask, NULL, &s_luzMuxTask_attr);
    s_btTaskHandle      = osThreadNew(BluetoothTask, NULL, &s_btTask_attr);

    /* ExerciseTask y ApuntadorUpdateTask se crean desde ya (para que el
     * heap libre reportado por MenuTask ya incluya su stack), pero nacen
     * suspendidas -- no hacen nada hasta el primer $RUN (Tareas_IniciarEjercicio
     * las reanuda a ambas). Solo deben correr durante el modo Ejercicio. */
    s_exerciseTaskHandle = osThreadNew(ExerciseTask, NULL, &s_exerciseTask_attr);
    if (s_exerciseTaskHandle != NULL) {
        osThreadSuspend(s_exerciseTaskHandle);
    }

    s_apuntadorUpdateTaskHandle = osThreadNew(ApuntadorUpdateTask, NULL, &s_apuntadorUpdateTask_attr);
    if (s_apuntadorUpdateTaskHandle != NULL) {
        osThreadSuspend(s_apuntadorUpdateTaskHandle);
    }
}
