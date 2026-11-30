/**
 * @file    Tareas_Interrupciones.h
 * @brief   Tareas RTOS e interrupciones del firmware real.
 *
 * @details Punto central para las tareas de FreeRTOS (CMSIS-RTOS v2) y los
 *          callbacks de interrupcion que ya estan validados y en uso.
 *
 *          Orden de uso desde main.c:
 *          1. osKernelInitialize()
 *          2. Tareas_InicializarMutex()  -- USER CODE BEGIN RTOS_MUTEX
 *          3. Tareas_CrearTareas()       -- USER CODE BEGIN RTOS_THREADS
 *          4. osKernelStart()
 *
 * @date    August 28, 2026
 * @author  César Pérez
 * @version 1.0.0
 */

#ifndef TAREAS_INTERRUPCIONES_H
#define TAREAS_INTERRUPCIONES_H

/* ========================  AMBIENTE / MUX LASER  =========================== */

/**
 * @brief  Ambientes de calibracion manual del laser -- cada uno selecciona
 *         un canal fijo del Mux_Laser (CD4051B) para ajustar la potencia y
 *         evitar rebotes segun el espacio donde se juega.
 * @note   AMBIENTE_INT_BLANCO es el default al arrancar/reconectar
 *         (Menu_Exercise.c, EX_NO_BT / Inicializacion.c).
 */
typedef enum {
    AMBIENTE_EXT_SOLEADO = 0,
    AMBIENTE_EXT_NUBLADO,
    AMBIENTE_EXT_OSCURO,
    AMBIENTE_INT_BLANCO,
    AMBIENTE_INT_OSCURO,
    AMBIENTE_TOTAL
} AmbienteModo_e;

/**
 * @brief  Aplica el canal del Mux_Laser correspondiente a `modo` y lo
 *         recuerda como el ambiente activo.
 * @note   Mientras haya un ambiente manual activo (siempre, en este alcance),
 *         LuzMuxTask (Tareas_Interrupciones.c) ya no toca el canal del mux
 *         por su cuenta -- solo sigue leyendo la bateria cada ciclo.
 */
void AmbienteMux_SetModo(AmbienteModo_e modo);

/** @brief Ambiente manual activo actualmente. */
AmbienteModo_e AmbienteMux_GetModoActual(void);

/**
 * @brief  Nombre corto del ambiente (<=8 caracteres), para una linea del menu.
 */
const char *AmbienteMux_GetNombreCorto(AmbienteModo_e modo);

/**
 * @brief  Nombre completo del ambiente ("Ext Soleado", etc., dos palabras),
 *         para el splash de confirmacion tras seleccionarlo.
 */
const char *AmbienteMux_GetNombreLargo(AmbienteModo_e modo);

/* ================================  API  =================================== */

/**
 * @brief  Crea los mutex compartidos entre tareas (por ahora, el del Logger).
 * @note   Llamar despues de osKernelInitialize(), antes de osKernelStart().
 */
void Tareas_InicializarMutex(void);

/**
 * @brief  Crea todas las tareas RTOS del firmware.
 * @note   Llamar despues de Tareas_InicializarMutex(), antes de osKernelStart().
 */
void Tareas_CrearTareas(void);

#endif /* TAREAS_INTERRUPCIONES_H */
