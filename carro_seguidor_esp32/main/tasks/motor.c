#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "car.h"
#include "driver/gpio.h"
#include "driver/ledc.h"

#define base_speed 575     // velocidad normal
#define base_speed_rapida 850  // velocidad despues del codigo VELOCIDAD
#define max_duty 1023
#define curve_slowdown 0.6f         // cuanto baja la velocidad base por cada unidad de |u| (0 = no frena en curvas)
#define curve_slowdown_rapida 1.0f  // igual pero en velocidad rapida, frena mas en curvas
#define min_base_speed 250          // velocidad base minima en curvas cerradas

// reversa (sin PID): cada rueda = base_speed_reversa +/- ganancia_reversa*error
#define base_speed_reversa 600      // velocidad de las dos ruedas con la linea centrada
#define ganancia_reversa 50         // cuanto cambia cada rueda por unidad de error (error va de -3 a 3)
#define min_speed_reversa 500       // ninguna rueda baja de aqui en reversa, para que siempre se mueva
static int velocidad_base = base_speed;
static float slowdown = curve_slowdown;
static motor_direccion_t direccion_actual = MOTOR_FRENO;


void motor_set_direccion(motor_direccion_t direccion){
    if(direccion == direccion_actual){
        return;
    }
    direccion_actual = direccion;

    switch(direccion){
        case MOTOR_ADELANTE:
            gpio_set_level(motor_IN1, 0);
            gpio_set_level(motor_IN2, 1);
            gpio_set_level(motor_IN3, 0);
            gpio_set_level(motor_IN4, 1);
            break;
        case MOTOR_ATRAS:
            gpio_set_level(motor_IN1, 1);
            gpio_set_level(motor_IN2, 0);
            gpio_set_level(motor_IN3, 1);
            gpio_set_level(motor_IN4, 0);
            break;
        case MOTOR_FRENO:
            gpio_set_level(motor_IN1, 1);
            gpio_set_level(motor_IN2, 1);
            gpio_set_level(motor_IN3, 1);
            gpio_set_level(motor_IN4, 1);
            break;
    }
}

void motor_init(void){
    // arranca frenado hasta recibir el codigo de Inicio
    direccion_actual = MOTOR_ADELANTE;  // fuerza a que motor_brake escriba los pines
    motor_brake();
}

void motor_brake(void){
    motor_set_direccion(MOTOR_FRENO);
    // PWM al maximo para que el freno sea activo (en un L298N con EN en bajo el motor queda suelto)
    ledc_set_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_1, max_duty);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_2, max_duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_1);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_2);
}

void motor_set_velocidad_rapida(bool rapida){
    velocidad_base = rapida ? base_speed_rapida : base_speed;
    slowdown = rapida ? curve_slowdown_rapida : curve_slowdown;
}

// reversa simple, sin PID: con la linea a la izquierda (error negativo) la rueda derecha
// retrocede mas rapido y el trasero se va a la izquierda; con la linea a la derecha, al reves
void motor_set_reversa(float error){
    motor_set_direccion(MOTOR_ATRAS);

    int speed_left = base_speed_reversa + (int)(ganancia_reversa*error);
    int speed_right = base_speed_reversa - (int)(ganancia_reversa*error);

    if(speed_left < min_speed_reversa){
        speed_left = min_speed_reversa;
    }
    if(speed_right < min_speed_reversa){
        speed_right = min_speed_reversa;
    }
    if(speed_left > max_duty){
        speed_left = max_duty;
    }
    if(speed_right > max_duty){
        speed_right = max_duty;
    }

    ledc_set_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_1, speed_left);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_2, speed_right);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_1);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_2);
}

void motor_set(float u){
    // frenar en curvas: entre mas correccion, menor velocidad base
    float minimo = velocidad_base < min_base_speed ? velocidad_base : min_base_speed;
    float base = velocidad_base - slowdown*fabsf(u);
    if(base < minimo){
        base = minimo;
    }

    // int con signo para que el limite inferior funcione
    int speed_left = (int)(base + u);
    int speed_right = (int)(base - u);

    if(speed_left > max_duty){
        speed_left = max_duty;
    }
    if(speed_right > max_duty){
        speed_right = max_duty;
    }
    if(speed_left < 0){
        speed_left = 0;
    }
    if(speed_right < 0){
        speed_right = 0;
    }

    ledc_set_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_1, speed_left);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_2, speed_right);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_1);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, motor_ldc_channel_2);
}
