// Coordinador Raspberry: interfaz, vision y envio real de un byte por I2C.
#include <opencv2/opencv.hpp>
#include <httplib.h>
#include "vista_control.hpp"
#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <utility>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>
#include <unistd.h>

// Resultados internos: los valores negativos nunca se envian al ESP32.
constexpr int NINGUNO = -1, INDETERMINADO = -2;
constexpr int ROJO = 1, VERDE = 2, AZUL = 3, AMARILLO = 4;
constexpr double FRACCION_MINIMA = 0.08;
constexpr int SATURACION_MINIMA = 80, BRILLO_MINIMO = 50;
// Azul y verde con criterios mas estrictos para no confundirlos con negro o sombras:
// en pixeles oscuros el ruido del sensor genera saturacion alta y tonos falsos,
// por eso se exige mas brillo, mas saturacion y que su canal (B o G) domine
// claramente sobre los otros dos (en negro los tres canales son parecidos).
constexpr int TONO_AZUL_MIN = 100, TONO_AZUL_MAX = 128;
constexpr int SATURACION_MINIMA_AZUL = 110, BRILLO_MINIMO_AZUL = 80;
constexpr int DOMINANCIA_AZUL = 40;  // B - max(G, R) minimo, de 0 a 255.
// Verde calibrado para verdes oscuros/azulados (tipo cinta verde oscura):
// G queda muy por encima de R y casi igual a B, por eso se separan
// las dos condiciones. El negro no pasa: alli G no supera a R por 20.
constexpr int TONO_VERDE_MIN = 35, TONO_VERDE_MAX = 99;   // Azul empieza en 100.
constexpr int SATURACION_MINIMA_VERDE = 60, BRILLO_MINIMO_VERDE = 40;
constexpr int VERDE_SOBRE_ROJO = 20; // G - R minimo.
constexpr int VERDE_SOBRE_AZUL = -10; // G - B minimo: se permite B hasta 10 sobre G (verde azulado).
// Limpieza de ruido: borra puntos sueltos de pocos pixeles en cada mascara.
constexpr int TAMANO_LIMPIEZA = 5;   // Lado del nucleo en pixeles (impar).
// Un color debe verse en estos cuadros seguidos antes de tomarse como valido.
// Evita que un parpadeo de luz de un solo cuadro dispare una orden.
constexpr int CUADROS_CONFIRMACION = 3;
// Estos son codigos de ACCION, no resultados del detector.
constexpr int INICIO = 0x00, FIN = 0xFF;
constexpr int BIF_DERECHA = 0x04, BIF_IZQUIERDA = 0x05;
constexpr const char* DISPOSITIVO_I2C = "/dev/i2c-1";
constexpr int DIRECCION_ESP32 = 0x08;
constexpr int ANCHO_CAPTURA = 820, ALTO_CAPTURA = 616;
constexpr int CUADRO_PORCENTAJE = 80;
constexpr int FPS_CAPTURA = 40; // Objetivo a validar en la camara real, no FPS garantizados.
constexpr int INTERVALO_VISTA_MS = 333; // Aproximadamente 3 JPEG/s; priorizar deteccion.
volatile std::sig_atomic_t terminar = 0;
void solicitarSalida(int) { terminar = 1; }

// Analiza una imagen BGR. No cuenta, no bloquea y no envia I2C.
int detectarColor(const cv::Mat& imagen, std::array<double, 4>& porcentajes) {
    porcentajes.fill(0);
    if (imagen.empty() || imagen.type() != CV_8UC3)
        return INDETERMINADO; //Condicion de error

    cv::Mat hsv, rojo1, rojo2, rojo, verde, azul, amarillo;
    cv::cvtColor(imagen, hsv, cv::COLOR_BGR2HSV); //Convierte BGR a HSV
         // HSV: tono H de 0 a 179; saturacion S y brillo V de 0 a 255.
    // El rojo aparece en los dos extremos de H.

    //Crear las mascaras de cada color, inrange es para revisar cada pixel
    cv::inRange(hsv, cv::Scalar(0, SATURACION_MINIMA, BRILLO_MINIMO),
                cv::Scalar(10, 255, 255), rojo1);
    cv::inRange(hsv, cv::Scalar(170, SATURACION_MINIMA, BRILLO_MINIMO),
                cv::Scalar(179, 255, 255), rojo2);
    cv::bitwise_or(rojo1, rojo2, rojo); //Or de los 2 rojos para unirlos en una sola mascara

    std::vector<cv::Mat> canales;
    cv::split(imagen, canales);                       // canales[0]=B, [1]=G, [2]=R
    // Mascara donde el canal 'principal' supera al mayor de los otros dos por 'margen'.
    // Mascara donde canal 'principal' - canal 'otro' >= margen (con signo, 16 bits).
    auto supera = [&](int principal, int otro, int margen) {
        cv::Mat diferencia, mascara;
        cv::subtract(canales[principal], canales[otro], diferencia, cv::noArray(), CV_16S);
        cv::compare(diferencia, margen, mascara, cv::CMP_GE);
        return mascara;
    };
    // Mascara donde el canal 'principal' supera a los otros dos por 'margen'.
    auto dominancia = [&](int principal, int otro1, int otro2, int margen) {
        cv::Mat mascara;
        cv::bitwise_and(supera(principal, otro1, margen), supera(principal, otro2, margen), mascara);
        return mascara;
    };

    // Verde: rango HSV + G claramente sobre R y al menos igual a B.
    cv::Mat verdeHSV, verdeBGR;
    cv::inRange(hsv, cv::Scalar(TONO_VERDE_MIN, SATURACION_MINIMA_VERDE, BRILLO_MINIMO_VERDE),
                cv::Scalar(TONO_VERDE_MAX, 255, 255), verdeHSV);
    cv::bitwise_and(supera(1, 2, VERDE_SOBRE_ROJO), supera(1, 0, VERDE_SOBRE_AZUL), verdeBGR);
    cv::bitwise_and(verdeHSV, verdeBGR, verde);
    // Azul: rango HSV estricto + dominancia del canal B en BGR.
    cv::Mat azulHSV;
    cv::inRange(hsv, cv::Scalar(TONO_AZUL_MIN, SATURACION_MINIMA_AZUL, BRILLO_MINIMO_AZUL),
                cv::Scalar(TONO_AZUL_MAX, 255, 255), azulHSV);
    cv::bitwise_and(azulHSV, dominancia(0, 1, 2, DOMINANCIA_AZUL), azul);
    // Rango inicial de amarillo; calibrar con el material y luz de la pista.
    cv::inRange(hsv, cv::Scalar(20, SATURACION_MINIMA, BRILLO_MINIMO),
                cv::Scalar(34, 255, 255), amarillo);

    // Apertura morfologica: elimina puntos sueltos de ruido (tipicos en zonas
    // oscuras) sin afectar las manchas grandes de color real.
    const cv::Mat nucleo = cv::getStructuringElement(
        cv::MORPH_ELLIPSE, cv::Size(TAMANO_LIMPIEZA, TAMANO_LIMPIEZA));
    for (cv::Mat* m : {&rojo, &verde, &azul, &amarillo})
        cv::morphologyEx(*m, *m, cv::MORPH_OPEN, nucleo);


    const double minimo = imagen.total() * FRACCION_MINIMA;
    const std::array<int,4> pixeles{cv::countNonZero(rojo),cv::countNonZero(verde),
                                  cv::countNonZero(azul),cv::countNonZero(amarillo)};
    bool hayRojo = pixeles[0] >= minimo, hayVerde = pixeles[1] >= minimo;
    bool hayAzul = pixeles[2] >= minimo, hayAmarillo = pixeles[3] >= minimo;
    for (size_t i=0; i<pixeles.size(); ++i)
        porcentajes[i] = 100.0 * pixeles[i] / imagen.total();

    if (int(hayRojo) + int(hayVerde) + int(hayAzul) + int(hayAmarillo) > 1)
        return INDETERMINADO; //Se detecto mas de 1 color
    if (hayRojo) return ROJO; //Regresar codigo correspondiente
    if (hayVerde) return VERDE; //Regresar codigo correspondiente
    if (hayAzul) return AZUL; //Regresar codigo correspondiente
    if (hayAmarillo) return AMARILLO;
    return NINGUNO; // No detecto ninguno de los cuatro colores.
}

const char* nombreColor(int color) { //Convertir el codigo hex a un string. (Eventualmente realizaraccion() recibira el string y mandara la accion correspondiente)
    switch (color) {
        case ROJO: return "ROJO";
        case VERDE: return "VERDE";
        case AZUL: return "AZUL";
        case AMARILLO: return "AMARILLO";
        case NINGUNO: return "NINGUNO";
        default: return "INDETERMINADO";
    }
}




struct Estado {
    int bus = -1; // Abierto una sola vez; solo el hilo principal transmite.
    ~Estado() { if (bus >= 0) close(bus); }
    std::mutex mutex;
    bool activo = false, iniciar = false, detener = false;
    std::array<int, 3> acciones{1, 2, 3};
    std::array<unsigned, 4> conteo{0, 0, 0, 0};
    std::string ramal = "derecha";
    std::string error;
    bool errorI2C = false;
    int ultimoCodigo = -1;
    std::string jpeg;
    std::chrono::steady_clock::time_point ultimaImagen{};
};
struct Bloqueo {
    int ultimoCodigoAceptado = -1;
    bool amarilloPresente = false;
};

// Sin temporizador: NINGUNO no borra el ultimo codigo aceptado.
// Amarillo puede repetir, pero solo una vez por presencia continua.
// Indeterminado no confirma salida. Inicio/Fin quedan fuera de este filtro.
// Se recuerda el intento aunque falle I2C, para no reenviar ciegamente.
bool LogicaBloqueo(int color, int codigo, Bloqueo& bloqueo) {
    if (color != NINGUNO && (color < ROJO || color > AMARILLO)) return false;
    if (color == AMARILLO) {
        if (codigo != BIF_DERECHA && codigo != BIF_IZQUIERDA) return false;
        if (bloqueo.amarilloPresente) return false;
        bloqueo.amarilloPresente = true;
    } else {
        bloqueo.amarilloPresente = false;
        if (color == NINGUNO) return false;
        if (codigo < 1 || codigo > 3 || codigo == bloqueo.ultimoCodigoAceptado) return false;
    }
    bloqueo.ultimoCodigoAceptado = codigo;
    return true;
}

// Unico punto de salida. Llamar con el mutex adquirido, desde el hilo principal.
// Una escritura por orden: nunca reenviar automaticamente tras un error.
bool EnviarCodigo(int codigo, Estado& estado) {
    if (!((codigo >= INICIO && codigo <= BIF_IZQUIERDA) || codigo == FIN)) {
        std::cerr << "Codigo de salida invalido: " << codigo << std::endl;
        return false;
    }
    const uint8_t byte = static_cast<uint8_t>(codigo);
    const ssize_t enviados = write(estado.bus, &byte, 1);
    if (enviados != 1) {
        if (enviados < 0) perror("Error de envio I2C");
        else std::cerr << "Escritura I2C incompleta\n";
        estado.errorI2C = true;
        std::cerr << "Orden " << codigo << " sin confirmacion de entrega; no se reintenta.\n";
        return false;
    }
    estado.errorI2C = false;
    estado.ultimoCodigo = codigo; // Solo actualizar cuando write acepta el byte.
    std::cout << "[I2C] Codigo enviado 0x"
              << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
              << codigo << std::dec << ", esperando nueva deteccion." << std::endl;
    return true;
}

const char* nombreAccion(int codigo) {
    switch (codigo) {
        case 1: return "frenar";
        case 2: return "retroceder";
        case 3: return "velocidad";
        default: return "invalida";
    }
}
int codigoAccion(const std::string& nombre) {
    for (int codigo = 1; codigo <= 3; ++codigo)
        if (nombre == nombreAccion(codigo)) return codigo;
    return -1;
}

int accionParaColor(int color, const Estado& estado) {
    if (color == AMARILLO)
        return estado.ramal == "derecha" ? BIF_DERECHA : BIF_IZQUIERDA;
    if (color >= ROJO && color <= AZUL) return estado.acciones[color - ROJO];
    return -1; // No convertir ausencia o ambiguedad en orden.
}

void CicloEjecucion(Estado& estado) {
    // Misma cadena de captura que la demo funcional.
    auto pipeline = [](int fps) {
        return "libcamerasrc ! video/x-raw,format=NV12,width=" + std::to_string(ANCHO_CAPTURA)
            + ",height=" + std::to_string(ALTO_CAPTURA) + ",framerate=" + std::to_string(fps)
            + "/1,colorimetry=bt601 ! videoconvert ! video/x-raw,format=BGR ! "
              "appsink max-buffers=1 drop=true sync=false";
    };
    cv::VideoCapture camara;
    bool abierta = false;
    try { abierta = camara.open(pipeline(FPS_CAPTURA), cv::CAP_GSTREAMER); }
    catch (const cv::Exception& e) { std::cerr << e.what() << std::endl; }
    if (terminar) return;
    if (!abierta) {
        std::cerr << "No se pudo abrir a " << FPS_CAPTURA << " FPS; probando 30 FPS.\n";
        camara.release();
        camara.open(pipeline(30), cv::CAP_GSTREAMER);
    }
    if (!camara.isOpened()) throw std::runtime_error("No se pudo abrir la camara");
    Bloqueo bloqueo;
    {
        std::lock_guard<std::mutex> acceso(estado.mutex);
        if (estado.detener || terminar) return;
        // Arrancar solo despues de abrir correctamente la camara.
        estado.iniciar = false;
        if (!EnviarCodigo(INICIO, estado)) {
            estado.error = "Fallo al enviar Inicio por I2C; ciclo no iniciado";
            return;
        }
        estado.activo = true;
        estado.conteo.fill(0);
    }
    cv::Mat imagen;
    int ultimoColor = -3; // Distinto de todos los resultados del detector.
    // Filtro temporal: el color candidato debe repetirse CUADROS_CONFIRMACION veces.
    int colorCandidato = NINGUNO, repeticiones = 0, colorEstable = NINGUNO;
    auto ultimaPublicacion = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto inicioMedicion = std::chrono::steady_clock::now();
    unsigned framesProcesados = 0;
    while (!terminar) {
        {
            std::lock_guard<std::mutex> acceso(estado.mutex);
            if (estado.detener) break;
        }
        // Igual que en la demo: read puede esperar al controlador de camara.
        if (!camara.read(imagen) || imagen.empty())
            throw std::runtime_error("Error de captura");
        if (imagen.cols < 4 || imagen.rows < 4)
            throw std::runtime_error("Tamano de imagen invalido");
        const int anchoRegion = std::max(1, imagen.cols * CUADRO_PORCENTAJE / 100);
        const int altoRegion = std::max(1, imagen.rows * CUADRO_PORCENTAJE / 100);
        cv::Rect region((imagen.cols-anchoRegion)/2, (imagen.rows-altoRegion)/2,
                        anchoRegion, altoRegion);
        std::array<double, 4> porcentajes{};
        const int colorCuadro = detectarColor(imagen(region), porcentajes);
        if (colorCuadro == colorCandidato) {
            if (repeticiones < CUADROS_CONFIRMACION) ++repeticiones;
        } else {
            colorCandidato = colorCuadro;
            repeticiones = 1;
        }
        // Mientras no se confirme el nuevo color, se mantiene el anterior estable.
        if (repeticiones >= CUADROS_CONFIRMACION) colorEstable = colorCandidato;
        const int color = colorEstable;
        // Dibujar DESPUES de detectar; no altera las mascaras ni el resultado.
        // Codificar fuera del mutex para no bloquear las solicitudes de control.
        std::string nuevoJpeg;
        const auto captura = std::chrono::steady_clock::now();
        ++framesProcesados;
        const double segundos = std::chrono::duration<double>(captura-inicioMedicion).count();
        if (segundos >= 5.0) {
            std::cout << "[RENDIMIENTO] " << framesProcesados/segundos
                      << " FPS procesados; imagen " << imagen.cols << 'x' << imagen.rows
                      << "; ROI " << anchoRegion << 'x' << altoRegion << std::endl;
            inicioMedicion=captura;framesProcesados=0;
        }
        if (captura - ultimaPublicacion >= std::chrono::milliseconds(INTERVALO_VISTA_MS)) {
            // Escalar textos segun la resolucion (referencia: 480 lineas).
            const double escala = imagen.rows / 480.0;
            const int grosor = std::max(1, static_cast<int>(escala + 0.5));
            auto py = [&](int y) { return static_cast<int>(y * escala); };
            cv::rectangle(imagen, region, cv::Scalar(0, 255, 255), 2 * grosor);
            cv::rectangle(imagen, cv::Rect(0, 0, imagen.cols, std::min(py(90), imagen.rows)),
                          cv::Scalar(0, 0, 0), cv::FILLED);
            cv::putText(imagen, nombreColor(color), cv::Point(py(10), py(25)),
                        cv::FONT_HERSHEY_SIMPLEX, 0.65 * escala, cv::Scalar(255, 255, 255), grosor);
            std::ostringstream texto;
            texto << std::fixed << std::setprecision(1)
                  << "R " << porcentajes[0] << "%  V " << porcentajes[1]
                  << "%  A " << porcentajes[2] << "%  Amarillo " << porcentajes[3] << "%";
            cv::putText(imagen, texto.str(), cv::Point(py(10), py(50)),
                        cv::FONT_HERSHEY_SIMPLEX, 0.5 * escala, cv::Scalar(255, 255, 255), grosor);
            std::ostringstream umbral;
            umbral << "Umbral: " << static_cast<int>(FRACCION_MINIMA * 100 + 0.5)
                   << "% de la region central (" << CUADRO_PORCENTAJE << "%)";
            cv::putText(imagen, umbral.str(), cv::Point(py(10), py(75)),
                        cv::FONT_HERSHEY_SIMPLEX, 0.5 * escala, cv::Scalar(255, 255, 255), grosor);
            std::vector<uchar> bytes;
            if (!cv::imencode(".jpg", imagen, bytes, {cv::IMWRITE_JPEG_QUALITY, 75}))
                throw std::runtime_error("No se pudo codificar la vista de camara");
            nuevoJpeg.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            ultimaPublicacion = captura;
        }
        std::lock_guard<std::mutex> acceso(estado.mutex);
        if (estado.detener || terminar) break;
        if (!nuevoJpeg.empty()) {
            estado.jpeg = std::move(nuevoJpeg);
            estado.ultimaImagen = captura;
        }
        if (color != ultimoColor) {
            std::cout << "[VISION] " << nombreColor(color) << std::endl;
            ultimoColor = color;
        }
        const int codigo = accionParaColor(color, estado);
        if (LogicaBloqueo(color, codigo, bloqueo)) {
            ++estado.conteo[color - 1];
            EnviarCodigo(codigo, estado);
        }
    }
}

// HTTP sirve la interfaz y la API directamente, sin proceso Python.
// Los handlers solicitan inicio/fin; solo el hilo principal controla la camara
// y llama EnviarCodigo(). La configuracion se protege con el mismo mutex.
void configurarAPI(httplib::Server& api, Estado& estado) {
    api.Get("/", [](const httplib::Request&, httplib::Response& r) {
        r.set_header("Cache-Control", "no-store");
        r.set_content(INTERFAZ_CONTROL, "text/html; charset=utf-8");
    });
    api.Get("/camara", [](const httplib::Request&, httplib::Response& r) {
        r.set_redirect("/#vista-camara");
    });
    api.Get("/api/camara.jpg", [&](const httplib::Request&, httplib::Response& r) {
        r.set_header("Cache-Control", "no-store");
        std::lock_guard<std::mutex> acceso(estado.mutex);
        if (!estado.activo || estado.detener || estado.jpeg.empty() ||
            std::chrono::steady_clock::now() - estado.ultimaImagen > std::chrono::seconds(2)) {
            r.status = 503;
            r.set_content("{\"error\":\"Camara detenida o sin imagen reciente\"}", "application/json");
            return;
        }
        r.set_content(estado.jpeg, "image/jpeg");
    });
    api.Get("/api/estado", [&](const httplib::Request&, httplib::Response& r) {
        std::lock_guard<std::mutex> acceso(estado.mutex);
        std::ostringstream json;
        json << "{\"en_movimiento\":" << (estado.activo ? "true" : "false")
             << ",\"iniciando\":" << (estado.iniciar ? "true" : "false")
             << ",\"modo\":\"i2c\",\"error\":\"" << estado.error << "\""
             << ",\"error_i2c\":" << (estado.errorI2C ? "true" : "false")
             << ",\"ultimo_codigo\":" << estado.ultimoCodigo
             << ",\"conteo\":{\"rojo\":" << estado.conteo[0]
             << ",\"verde\":" << estado.conteo[1] << ",\"azul\":" << estado.conteo[2]
             << ",\"amarillo\":" << estado.conteo[3]
             << "},\"asignacion\":{\"rojo\":\"" << nombreAccion(estado.acciones[0])
             << "\",\"verde\":\"" << nombreAccion(estado.acciones[1])
             << "\",\"azul\":\"" << nombreAccion(estado.acciones[2])
             << "\"},\"bifurcacion\":\"" << estado.ramal << "\"}";
        r.set_header("Cache-Control", "no-store");
        r.set_content(json.str(), "application/json");
    });
    api.Post("/api/inicio", [&](const httplib::Request&, httplib::Response& r) {
        std::lock_guard<std::mutex> acceso(estado.mutex);
        if (estado.detener) {
            r.status = 409;
            r.set_content("{\"error\":\"Esperar a que termine la parada\"}", "application/json");
            return;
        }
        if (!estado.activo && !estado.iniciar) {
            estado.iniciar = true;
            estado.error.clear();
        }
        r.status = 202;
        r.set_content("{\"ok\":true}", "application/json");
    });
    api.Post("/api/fin", [&](const httplib::Request&, httplib::Response& r) {
        std::lock_guard<std::mutex> acceso(estado.mutex);
        estado.detener = true;
        r.status = 202;
        r.set_content("{\"ok\":true}", "application/json");
    });
    api.Post("/api/config", [&](const httplib::Request& q, httplib::Response& r) {
        std::lock_guard<std::mutex> acceso(estado.mutex);
        if (estado.activo || estado.iniciar || estado.detener) {
            r.status = 409;
            r.set_content("{\"error\":\"Detenga el ciclo antes de configurar\"}", "application/json");
            return;
        }
        std::array<int, 3> acciones{codigoAccion(q.get_param_value("rojo")),
            codigoAccion(q.get_param_value("verde")), codigoAccion(q.get_param_value("azul"))};
        const auto ramal = q.get_param_value("bifurcacion");
        if (acciones[0] < 0 || acciones[1] < 0 || acciones[2] < 0 ||
            acciones[0] == acciones[1] || acciones[0] == acciones[2] || acciones[1] == acciones[2] ||
            (ramal != "derecha" && ramal != "izquierda")) {
            r.status = 400;
            r.set_content("{\"error\":\"Asignacion o ramal invalido\"}", "application/json");
            return;
        }
        estado.acciones = acciones;
        estado.ramal = ramal; // Amarillo dispara la direccion elegida.
        r.set_content("{\"ok\":true}", "application/json");
    });
}

int main() {
    std::signal(SIGINT, solicitarSalida);
    std::signal(SIGTERM, solicitarSalida);
    Estado estado;
    estado.bus = open(DISPOSITIVO_I2C, O_RDWR);
    if (estado.bus < 0) {
        perror("No se pudo abrir /dev/i2c-1");
        return 1;
    }
    if (ioctl(estado.bus, I2C_SLAVE, DIRECCION_ESP32) < 0) {
        perror("No se pudo seleccionar direccion I2C 0x08");
        return 1;
    }
    httplib::Server api;
    api.new_task_queue = [] { return new httplib::ThreadPool(2); };
    api.set_read_timeout(2, 0);
    api.set_write_timeout(2, 0);
    configurarAPI(api, estado);
    if (!api.bind_to_port("0.0.0.0", 8000)) {
        std::cerr << "No se pudo abrir el puerto 8000. Detenga servidor.py u otro ciclo_main.\n";
        return 1;
    }
    std::atomic<bool> servidorFinalizado{false};
    std::thread servidor([&] { api.listen_after_bind(); servidorFinalizado = true; });
    std::cout << "Control y camara: http://<IP-de-la-Raspberry>:8000 (un solo programa C++).\n"
              << "Esperando Inicio. I2C real: /dev/i2c-1, destino 0x08.\n";
    while (!terminar && !servidorFinalizado) {
        bool comenzar;
        {
            std::lock_guard<std::mutex> acceso(estado.mutex);
            if (estado.detener) {
                estado.iniciar = false;
                estado.detener = false;
                EnviarCodigo(FIN, estado);
            }
            comenzar = estado.iniciar;
        }
        if (!comenzar) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        try {
            CicloEjecucion(estado);
        } catch (const std::exception& e) {
            std::cerr << e.what() << std::endl;
            std::lock_guard<std::mutex> acceso(estado.mutex);
            estado.error = "Fallo de camara o procesamiento; revisar terminal";
        }
        {
            std::lock_guard<std::mutex> acceso(estado.mutex);
            EnviarCodigo(FIN, estado);
            estado.activo = estado.iniciar = estado.detener = false;
            estado.jpeg.clear();
        }
        std::cout << "Ciclo detenido. Esperando Inicio.\n";
    }
    api.stop();
    servidor.join();
    return 0;
}