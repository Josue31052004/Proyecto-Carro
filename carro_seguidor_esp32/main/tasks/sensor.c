#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "car.h"

#define kp 200
#define ki 0.0
#define kd 120

#define LOOP_MS 2       // periodo del lazo de control
#define LOG_EVERY 100   // imprimir cada N ciclos (100 * 2ms = 200ms)
#define error_perdido 3.0f  // error cuando ningun sensor ve la linea
#define D_WINDOW 10     // la derivada compara contra el error de hace N ciclos (10 * 2ms = 20ms); 1 = derivada normal

#define umbralr2 1000
#define umbralr1 1000
#define umbralc 1000
#define umbral1 1000
#define umbral2 1000
#define MUESTRAS_ADC 4    // lecturas promediadas por sensor en cada ciclo

#define TIEMPO_FRENADO_MS 10000     // accion frenar: 10 s detenido
#define TIEMPO_RETROCESO_MS 3000    // accion retroceder: 3 s en reversa
#define TIEMPO_BIFURCACION_MS 1500  // tiempo que se sigue el ramal elegido despues del aviso de bifurcacion
#define UMBRAL_BIFURCACION 300      // umbral de los sensores del lado elegido mientras dura la bifurcacion
#define CICLOS_RAMAL_TOMADO 25      // ciclos viendo una sola linea despues de la Y para dar el ramal por tomado (25 * 2ms = 50ms)

typedef enum {
    ESTADO_DETENIDO,
    ESTADO_SIGUIENDO,
    ESTADO_FRENANDO,
    ESTADO_RETROCEDIENDO
} estado_carro_t;

int sensor_r2 = 0;
int sensor_r1 = 0;
int sensor_c = 0;
int sensor_l1 = 0;
int sensor_l2 = 0;

float error = 0.0f;
float last_error = 0.0f;
float suma_error = 0.0f;

float position = 0.0f;

float p_term = 0.0f;
float i_term = 0.0f;
float d_term = 0.0f;

float u = 0.0f;

static estado_carro_t estado = ESTADO_DETENIDO;
static TickType_t accion_inicio = 0;      // tick en que empezo el frenado o el retroceso
static bool velocidad_rapida = false;
static int bifurcacion_lado = 0;          // 1 derecha, -1 izquierda, 0 sin bifurcacion activa
static TickType_t bifurcacion_inicio = 0;
static bool bifurcacion_abierta = false;  // ya se vieron los dos ramales separados
static int ciclos_un_ramal = 0;           // ciclos seguidos viendo una sola linea despues de abrirse la Y

static float last_position = 0.0f;  // ultima posicion donde un sensor vio la linea
static float error_hist[D_WINDOW] = {0};  // errores de los ultimos D_WINDOW ciclos para la derivada
static int hist_idx = 0;


// promedio de varias lecturas para que un pico de ruido suelto no encienda el sensor
static int leer_sensor(adc_oneshot_unit_handle_t handle, adc_channel_t canal){
    int suma = 0;
    int valor = 0;
    for(int i = 0; i < MUESTRAS_ADC; i++){
        ESP_ERROR_CHECK(adc_oneshot_read(handle, canal, &valor));
        suma += valor;
    }
    return suma / MUESTRAS_ADC;
}

static void reset_pid(void){
    error = 0.0f;
    last_error = 0.0f;
    suma_error = 0.0f;
    last_position = 0.0f;
    memset(error_hist, 0, sizeof(error_hist));
    hist_idx = 0;
}

// posicion del sensor activo mas cercano al lado elegido, para tomar un ramal de la Y
// no se promedia con los vecinos porque al abrirse la Y los dos ramales quedan pegados
// d[] va de izquierda a derecha: L2, L1, C, R1, R2 (pesos -2 a 2)
static float posicion_lado(const int *d, int lado){
    int i = lado > 0 ? 4 : 0;
    int paso = lado > 0 ? -1 : 1;

    for(; i >= 0 && i < 5; i += paso){
        if(d[i]){
            return (float)(i - 2);
        }
    }
    return 0.0f;
}

// cantidad de grupos separados de sensores activos: 2 o mas significa que se ven los dos ramales de la Y
static int contar_grupos(const int *d){
    int grupos = 0;
    for(int i = 0; i < 5; i++){
        if(d[i] && (i == 0 || !d[i - 1])){
            grupos++;
        }
    }
    return grupos;
}

static const char *nombre_estado(estado_carro_t e){
    switch(e){
        case ESTADO_DETENIDO:      return "DETENIDO";
        case ESTADO_SIGUIENDO:     return "SIGUIENDO";
        case ESTADO_FRENANDO:      return "FRENANDO";
        case ESTADO_RETROCEDIENDO: return "RETROCEDIENDO";
    }
    return "?";
}

static const char *nombre_codigo(uint8_t codigo){
    switch(codigo){
        case CODIGO_INICIO:        return "INICIO";
        case CODIGO_FIN:           return "FIN";
        case CODIGO_FRENAR:        return "FRENAR";
        case CODIGO_RETROCEDER:    return "RETROCEDER";
        case CODIGO_VELOCIDAD:     return "VELOCIDAD";
        case CODIGO_BIF_DERECHA:   return "BIF_DERECHA";
        case CODIGO_BIF_IZQUIERDA: return "BIF_IZQUIERDA";
    }
    return "DESCONOCIDO";
}

static void set_velocidad(bool rapida){
    if(rapida != velocidad_rapida){
        ESP_LOGI("I2C", "Velocidad: %s", rapida ? "RAPIDA" : "NORMAL");
    }
    velocidad_rapida = rapida;
    motor_set_velocidad_rapida(rapida);
}

static void procesar_codigo(uint8_t codigo, TickType_t ahora){
    // Fin se obedece siempre; Inicio solo si esta detenido; las acciones solo mientras va siguiendo la linea
    estado_carro_t estado_previo = estado;
    bool aceptado = true;

    ESP_LOGI("I2C", "Recibido 0x%02X (%s) en estado %s", codigo, nombre_codigo(codigo), nombre_estado(estado));

    switch(codigo){
        case CODIGO_INICIO:
            if(estado == ESTADO_DETENIDO){
                reset_pid();
                bifurcacion_lado = 0;
                set_velocidad(false);
                estado = ESTADO_SIGUIENDO;
            }
            else{
                aceptado = false;
            }
            break;
        case CODIGO_FIN:
            set_velocidad(false);
            estado = ESTADO_DETENIDO;
            break;
        case CODIGO_FRENAR:
            if(estado == ESTADO_SIGUIENDO){
                set_velocidad(false);  // frenar o retroceder regresan a la velocidad normal
                estado = ESTADO_FRENANDO;
                accion_inicio = ahora;
            }
            else{
                aceptado = false;
            }
            break;
        case CODIGO_RETROCEDER:
            if(estado == ESTADO_SIGUIENDO){
                set_velocidad(false);
                last_position = 0.0f;  // la reversa arranca recta aunque sobre el color no se vea la linea
                estado = ESTADO_RETROCEDIENDO;
                accion_inicio = ahora;
            }
            else{
                aceptado = false;
            }
            break;
        case CODIGO_VELOCIDAD:
            if(estado == ESTADO_SIGUIENDO){
                set_velocidad(true);
            }
            else{
                aceptado = false;
            }
            break;
        case CODIGO_BIF_DERECHA:
        case CODIGO_BIF_IZQUIERDA:
            if(estado == ESTADO_SIGUIENDO){
                bifurcacion_lado = codigo == CODIGO_BIF_DERECHA ? 1 : -1;
                bifurcacion_inicio = ahora;
                bifurcacion_abierta = false;
                ciclos_un_ramal = 0;
            }
            else{
                aceptado = false;
            }
            break;
        default:
            ESP_LOGW("I2C", "Codigo desconocido 0x%02X, se ignora", codigo);
            return;
    }

    if(!aceptado){
        ESP_LOGW("I2C", "%s ignorado: no aplica en estado %s", nombre_codigo(codigo), nombre_estado(estado));
    }
    else if(estado != estado_previo){
        ESP_LOGI("I2C", "Estado: %s -> %s", nombre_estado(estado_previo), nombre_estado(estado));
    }
}

void pid_sensor_control(void *pvParameters)
{
    TickType_t last_wake = xTaskGetTickCount();
    int log_count = 0;

    while (1)
    {
        TickType_t ahora = xTaskGetTickCount();

        uint8_t codigo;
        while(communication_recibir_codigo(&codigo)){
            procesar_codigo(codigo, ahora);
        }

        sensor_r2 = leer_sensor(adc1_handle, ADC_CHANNEL_6);
        sensor_r1 = leer_sensor(adc2_handle, ADC_CHANNEL_0);
        sensor_c = leer_sensor(adc1_handle, ADC_CHANNEL_3);
        sensor_l1 = leer_sensor(adc1_handle, ADC_CHANNEL_4);
        sensor_l2 = leer_sensor(adc1_handle, ADC_CHANNEL_0);

        int digital_r2 = sensor_r2 > umbralr2 ? 1 : 0;
        int digital_r1 = sensor_r1 > umbralr1 ? 1 : 0;
        int digital_c = sensor_c > umbralc ? 1 : 0;
        int digital_l1 = sensor_l1 > umbral1 ? 1 : 0;
        int digital_l2 = sensor_l2 > umbral2 ? 1 : 0;

        if(bifurcacion_lado != 0 && (ahora - bifurcacion_inicio) >= pdMS_TO_TICKS(TIEMPO_BIFURCACION_MS)){
            bifurcacion_lado = 0;
            ESP_LOGI("I2C", "Fin de la ventana de bifurcacion");
        }

        // el lado elegido usa un umbral mas bajo para ver su ramal antes que el del otro lado
        if(bifurcacion_lado < 0){
            digital_l2 = sensor_l2 > UMBRAL_BIFURCACION ? 1 : digital_l2;
            digital_l1 = sensor_l1 > UMBRAL_BIFURCACION ? 1 : digital_l1;
        }
        else if(bifurcacion_lado > 0){
            digital_r2 = sensor_r2 > UMBRAL_BIFURCACION ? 1 : digital_r2;
            digital_r1 = sensor_r1 > UMBRAL_BIFURCACION ? 1 : digital_r1;
        }

        int suma_sensores = digital_l2 + digital_l1 + digital_c + digital_r1 + digital_r2;

        int d[5] = {digital_l2, digital_l1, digital_c, digital_r1, digital_r2};
        int grupos = contar_grupos(d);

        if(bifurcacion_lado != 0){
            if(grupos >= 2){
                bifurcacion_abierta = true;
                ciclos_un_ramal = 0;
            }
            else if(bifurcacion_abierta && ++ciclos_un_ramal >= CICLOS_RAMAL_TOMADO){
                // despues de la Y ya solo se ve el ramal elegido: volver al seguimiento normal
                bifurcacion_lado = 0;
                ESP_LOGI("I2C", "Ramal tomado, fin de la bifurcacion");
            }
        }

        if(suma_sensores > 0){
            if(bifurcacion_lado != 0 && grupos >= 2){
                // en la Y se ven los dos ramales: seguir solo el del lado elegido
                position = posicion_lado(d, bifurcacion_lado);
            }
            else{
                position = (digital_l2*-2.0f + digital_l1*-1.0f + digital_c*0.0f + digital_r1*1.0f + digital_r2*2.0f) / (float)suma_sensores;
            }
            error = position - 0.0f;
            last_position = position;
        }
        else if(last_position >= 2.0f || last_position <= -2.0f){
            // se vio por ultima vez en L2 o R2: la linea salio por fuera, girar fuerte hacia ese lado
            error = last_position > 0.0f ? error_perdido : -error_perdido;
        }
        else{
            // la linea esta en el hueco entre dos sensores: mantener la ultima posicion vista
            error = last_position;
        }

        p_term = error*kp;
        suma_error = suma_error + error;
        i_term = suma_error*ki;
        // derivada contra el error de hace D_WINDOW ciclos: con la de un solo ciclo (2ms) el
        // freno dura tan poco que los motores no lo sienten y el carro oscila
        d_term = (error - error_hist[hist_idx])*kd;
        error_hist[hist_idx] = error;
        hist_idx = (hist_idx + 1) % D_WINDOW;

        u = p_term + i_term + d_term;
        last_error = error;

        switch(estado){
            case ESTADO_DETENIDO:
                motor_brake();
                break;
            case ESTADO_FRENANDO:
                motor_brake();
                if((ahora - accion_inicio) >= pdMS_TO_TICKS(TIEMPO_FRENADO_MS)){
                    estado = ESTADO_SIGUIENDO;
                    ESP_LOGI("I2C", "Fin del frenado -> SIGUIENDO");
                }
                break;
            case ESTADO_RETROCEDIENDO:
                // en reversa no se usa el PID: cada rueda se ajusta directo con el error
                motor_set_reversa(error);
                if((ahora - accion_inicio) >= pdMS_TO_TICKS(TIEMPO_RETROCESO_MS)){
                    estado = ESTADO_SIGUIENDO;
                    ESP_LOGI("I2C", "Fin del retroceso -> SIGUIENDO");
                }
                break;
            case ESTADO_SIGUIENDO:
                motor_set_direccion(MOTOR_ADELANTE);
                motor_set(u);
                break;
        }

        if(++log_count >= LOG_EVERY){
            log_count = 0;
            ESP_LOGI("SENSORES", "R2: %d, R1: %d, C: %d, L1: %d, L2: %d", sensor_r2, sensor_r1, sensor_c, sensor_l1, sensor_l2);
            ESP_LOGI("SENSORES", "Digital L2-R2: %d%d%d%d%d", digital_l2, digital_l1, digital_c, digital_r1, digital_r2);
            ESP_LOGI("PID", "Estado: %s, Error: %.2f, P: %.2f, D: %.2f, U: %.2f", nombre_estado(estado), error, p_term, d_term, u);
        }

        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(LOOP_MS));
    }
}
