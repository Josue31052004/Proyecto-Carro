#ifndef CAR_H
#define CAR_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"
#include "esp_log.h"
#include "esp_adc/adc_oneshot.h"
#include "driver/i2c_slave.h"
#include "driver/ledc.h"
#include "freertos/queue.h"



extern adc_oneshot_unit_handle_t adc1_handle;
extern adc_oneshot_unit_handle_t adc2_handle;  // ADC2 no funciona si se activa el WiFi



//I2C
// codigos de un byte que envia el maestro I2C; la funcion de cada uno esta en procesar_codigo() de sensor.c
#define CODIGO_INICIO        0x00
#define CODIGO_FIN           0xFF
#define CODIGO_FRENAR        0x01
#define CODIGO_RETROCEDER    0x02
#define CODIGO_VELOCIDAD     0x03
#define CODIGO_BIF_DERECHA   0x04
#define CODIGO_BIF_IZQUIERDA 0x05

typedef struct {
    i2c_slave_dev_handle_t handle;
    QueueHandle_t event_queue; // cola de codigos recibidos (uint8_t)
} app_context_t;

extern app_context_t context;



//MOTORES
// pines definidos solo aqui para que main.c y motor.c no se desincronicen
#define motor_pin_left 25
#define motor_pin_right 26
#define motor_IN1 13  // IN1/IN2: rueda derecha
#define motor_IN2 27
#define motor_IN3 15  // IN3/IN4: rueda izquierda
#define motor_IN4 14
#define motor_ldc_channel_1 LEDC_CHANNEL_0
#define motor_ldc_channel_2 LEDC_CHANNEL_1

typedef enum {
    MOTOR_ADELANTE,
    MOTOR_ATRAS,
    MOTOR_FRENO
} motor_direccion_t;



void pid_sensor_control(void *pvParameters);

void motor_init(void);
void motor_set(float u);
void motor_set_direccion(motor_direccion_t direccion);
void motor_brake(void);
void motor_set_velocidad_rapida(bool rapida);
void motor_set_reversa(float error);
void motor_set_arranque(bool activo);

void communication_init(void);
bool communication_recibir_codigo(uint8_t *codigo);



#endif