#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "car.h"
#include "driver/gpio.h"
#include "driver/ledc.h"

#define base_speed 600     // velocidad normal
#define base_speed_rapida 850  // velocidad despues del codigo VELOCIDAD
#define max_duty 1023
#define curve_slowdown 0.7f         // cuanto baja la velocidad base por cada unidad de |u| (0 = no frena en curvas)
#define curve_slowdown_rapida 1.0f  // igual pero en velocidad rapida, frena mas en curvas
#define min_base_speed 250          // velocidad base minima en curvas cerradas
#define base_speed_arranque 800     // velocidad base maxima del empujon de arranque (vence la friccion estatica)
#define inicio_rampa 400            // velocidad base con la que empieza la rampa de arranque hacia adelante
#define TIEMPO_RAMPA_MS 200         // tiempo que tarda la rampa en subir hasta la velocidad del empujon

// reversa: cada rueda = base_speed_reversa +/- (P*error + D*derivada + ajuste)
// En reversa los sensores quedan DETRAS de las ruedas motrices (como retroceder con un remolque):
// la proporcional sola es inestable y hace que el carro oscile cada vez mas y se vaya a un lado.
// Por eso en reversa la que manda es la derivada (el angulo del carro respecto a la linea)
// y la proporcional es muy pequena.
#define base_speed_reversa 580    // velocidad de las dos ruedas con la linea centrada
#define ganancia_reversa 7          // P en reversa (antes 50); subir de 1 en 1 si tarda mucho en centrarse
#define ganancia_reversa_d 300      // D en reversa; bajarla si en reversa vibra/zigzaguea rapido
#define D_WINDOW_REVERSA 10         // la derivada compara contra el error de hace N llamadas (10 * 2ms = 20ms)
#define ajuste_reversa -10            // compensa motores desiguales en reversa (ver motor_set_reversa)
#define min_speed_reversa 500       // ninguna rueda baja de aqui en reversa, para que siempre se mueva
#define base_speed_arranque_reversa 750  // velocidad base maxima del empujon al empezar a retroceder
#define inicio_rampa_reversa 500    // velocidad base con la que empieza la rampa de reversa
static int velocidad_base = base_speed;
static float slowdown = curve_slowdown;
static motor_direccion_t direccion_actual = MOTOR_FRENO;
static bool arranque_activo = false;   // true durante el empujon de arranque
static TickType_t arranque_tick = 0;   // tick en que empezo el empujon (inicio de la rampa)
static float error_hist_reversa[D_WINDOW_REVERSA] = {0};  // errores de las ultimas llamadas en reversa
static int idx_reversa = 0;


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

// empujon de arranque con rampa: la velocidad base sube poco a poco desde inicio_rampa hasta
// base_speed_arranque (o desde inicio_rampa_reversa hasta base_speed_arranque_reversa) en
// TIEMPO_RAMPA_MS y se queda ahi hasta que sensor.c apaga el empujon.
// Asi la corriente de arranque se reparte y no cae el voltaje de la bateria.
void motor_set_arranque(bool activo){
    if(activo){
        arranque_tick = xTaskGetTickCount();
    }
    arranque_activo = activo;
}

// velocidad base durante el arranque: va de 'desde' a 'hasta' en TIEMPO_RAMPA_MS
static int base_rampa(int desde, int hasta){
    TickType_t t = xTaskGetTickCount() - arranque_tick;
    TickType_t total = pdMS_TO_TICKS(TIEMPO_RAMPA_MS);
    if(total == 0 || t >= total){
        return hasta;
    }
    return desde + (int)((hasta - desde) * (float)t / (float)total);
}

// reversa con PD: con la linea a la izquierda (error negativo) la rueda derecha
// retrocede mas rapido y el trasero se va a la izquierda; con la linea a la derecha, al reves.
// La derivada frena el giro cuando la linea ya viene regresando al centro, para que no se pase.
// ajuste_reversa: si con la linea recta el log en RETROCEDIENDO muestra el error casi siempre
// negativo, poner ajuste_reversa negativo (empezar con -5 y bajar de 5 en 5); si es positivo, positivo.
void motor_set_reversa(float error){
    if(direccion_actual != MOTOR_ATRAS){
        // recien empieza la reversa: llenar la historia con el error actual para que la derivada arranque en 0
        for(int i = 0; i < D_WINDOW_REVERSA; i++){
            error_hist_reversa[i] = error;
        }
        idx_reversa = 0;
    }
    motor_set_direccion(MOTOR_ATRAS);

    float derivada = error - error_hist_reversa[idx_reversa];
    error_hist_reversa[idx_reversa] = error;
    idx_reversa = (idx_reversa + 1) % D_WINDOW_REVERSA;

    float correccion = ganancia_reversa*error + ganancia_reversa_d*derivada + ajuste_reversa;
    int base_rev = base_speed_reversa;
    if(arranque_activo){
        int objetivo = base_speed_reversa > base_speed_arranque_reversa ? base_speed_reversa : base_speed_arranque_reversa;
        base_rev = base_rampa(inicio_rampa_reversa, objetivo);
    }
    int speed_left = base_rev + (int)correccion;
    int speed_right = base_rev - (int)correccion;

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
    int base_actual = velocidad_base;
    if(arranque_activo){
        // si ya va en velocidad rapida (mayor que el empujon), la rampa sube hasta esa
        int objetivo = velocidad_base > base_speed_arranque ? velocidad_base : base_speed_arranque;
        base_actual = base_rampa(inicio_rampa, objetivo);
    }
    float minimo = base_actual < min_base_speed ? base_actual : min_base_speed;
    float base = base_actual - slowdown*fabsf(u);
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