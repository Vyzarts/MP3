#define TEST_TONE 0 // 1 = Tono de prueba 440 Hz (sin SD) | 0 = Reproducir desde MicroSD

#include <cstdio>
#include <cstring>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/time.h"
#include "hardware/pwm.h"
#include "hardware/irq.h"
#include "ff.h" // Librería FatFS para la MicroSD

//----------------------- 1. DEFINICIÓN DE PINES --------------------
constexpr uint PIN_BTN_PLAY = 12;
constexpr uint PIN_BTN_VOL_UP = 11;
constexpr uint PIN_BTN_VOL_DOWN = 10;

constexpr uint PIN_AUDIO_L = 26; // PWM Slice 5, Canal A
constexpr uint PIN_AUDIO_R = 27; // PWM Slice 5, Canal B

//=========== 2. VARIABLES COMPARTIDAS ENTRE NÚCLEOS =================
volatile bool is_playing = true;
volatile int volume_level = 8; // Rango de 0 (silencio) a 16 (máximo)

constexpr uint32_t BUFFER_SIZE = 8192;
int16_t audio_buffer[BUFFER_SIZE];
volatile uint32_t write_idx = 0; // Donde escribe el Core 0
volatile uint32_t read_idx = 0;  // Donde lee el Core 1 (PWM)

//================ 3. CONFIGURACIÓN DE AUDIO PWM (CORE 1) =============
bool __isr audio_timer_callback(repeating_timer_t *rt) {
    // Si está en pausa o el buffer está vacío, mandamos silencio (mitad del ciclo PWM: 512)
    if (!is_playing || (read_idx == write_idx)) {
        pwm_set_gpio_level(PIN_AUDIO_L, 512);
        pwm_set_gpio_level(PIN_AUDIO_R, 512);
        return true;
    }

    // Leemos muestra Izquierda y Derecha (PCM 16-bit con signo: -32768 a +32767)
    int32_t left = audio_buffer[read_idx & (BUFFER_SIZE - 1)];
    read_idx++;
    int32_t right = audio_buffer[read_idx & (BUFFER_SIZE - 1)];
    read_idx++;

    // Aplicamos control de volumen por software
    left = (left * volume_level) / 16;
    right = (right * volume_level) / 16;

    // Convertimos de rango [-32768, 32767] a rango PWM [0, 1023] (10 bits)
    uint16_t pwm_l = static_cast<uint16_t>((left + 32768) >> 6);
    uint16_t pwm_r = static_cast<uint16_t>((right + 32768) >> 6);

    pwm_set_gpio_level(PIN_AUDIO_L, pwm_l);
    pwm_set_gpio_level(PIN_AUDIO_R, pwm_r);

    return true;
}

void core1_audio_task() {
    // Configuramos GP26 y GP27 como salida PWM
    gpio_set_function(PIN_AUDIO_L, GPIO_FUNC_PWM);
    gpio_set_function(PIN_AUDIO_R, GPIO_FUNC_PWM);

    // Reloj base = 125 MHz. Con Wrap = 1023 (10 bits), frecuencia PWM = ~122 kHz (inaudible)
    uint slice_num = pwm_gpio_to_slice_num(PIN_AUDIO_L);
    pwm_config config = pwm_get_default_config();
    pwm_config_set_wrap(&config, 1023);
    pwm_config_set_clkdiv(&config, 1.0f);
    pwm_init(slice_num, &config, false);

    // Arrancamos ambos canales en silencio (512) antes de habilitar el PWM
    pwm_set_gpio_level(PIN_AUDIO_L, 512);
    pwm_set_gpio_level(PIN_AUDIO_R, 512);
    pwm_set_enabled(slice_num, true);

    // Creamos un alarm pool exclusivo para el Core 1 (deja libre al Core 0 para leer la SD)
    alarm_pool_t *core1_pool = alarm_pool_create_with_unused_hardware_alarm(1);
    static repeating_timer_t audio_timer;
    alarm_pool_add_repeating_timer_us(core1_pool, -23, audio_timer_callback, nullptr, &audio_timer);

    while (true) {
        tight_loop_contents();
    }
}

// ================ 4. LECTURA DE BOTONES CON ANTIRREBOTE ============
void check_buttons() {
    static uint32_t last_press_time = 0;
    uint32_t now = to_ms_since_boot(get_absolute_time());

    if (now - last_press_time < 200) return;

    if (!gpio_get(PIN_BTN_PLAY)) {
        is_playing = !is_playing;
        if (is_playing) {
            printf("[BOTON] Reproduciendo musica...\n");
        } else {
            printf("[BOTON] Musica en pausa\n");
        }
        last_press_time = now;
    } else if (!gpio_get(PIN_BTN_VOL_UP)) {
        if (volume_level < 16) volume_level++;
        printf("[BOTON] Subiendo volumen -> Nivel: %d/16\n", volume_level);
        last_press_time = now;
    } else if (!gpio_get(PIN_BTN_VOL_DOWN)) {
        if (volume_level > 0) volume_level--;
        printf("[BOTON] Bajando volumen  -> Nivel: %d/16\n", volume_level);
        last_press_time = now;
    }
}

// ================= 5. BUSCAR PRIMER ARCHIVO .WAV EN LA RAÍZ =================
bool find_first_wav(char* out_filename, size_t max_len) {
    DIR dir;
    FILINFO fno;
    if (f_opendir(&dir, "/") != FR_OK) return false;

    while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
        if (!(fno.fattrib & AM_DIR)) {
            size_t len = strlen(fno.fname);
            if (len > 4 && (strcasecmp(&fno.fname[len - 4], ".wav") == 0)) {
                strncpy(out_filename, fno.fname, max_len - 1);
                out_filename[max_len - 1] = '\0';
                f_closedir(&dir);
                return true;
            }
        }
    }
    f_closedir(&dir);
    return false;
}

//============================= PROGRAMA PRINCIPAL (CORE 0) ================
int main() {
    stdio_init_all();
    while (!stdio_usb_connected()) {
        sleep_ms(100);
    }
    sleep_ms(200);

    printf("=== Iniciando Reproductor WAV ===\n");

    const uint btns[] = {PIN_BTN_PLAY, PIN_BTN_VOL_UP, PIN_BTN_VOL_DOWN};
    for (uint pin : btns) {
        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_pull_up(pin);
    }       

#if TEST_TONE
    multicore_launch_core1(core1_audio_task);
    printf("[TEST] Modo tono de prueba 440 Hz activo (MicroSD desactivada).\n");
    int16_t tone_val = 4000;
    int count = 0;

    while (true) {
        check_buttons();

        if (is_playing) {
            uint32_t space_available = BUFFER_SIZE - (write_idx - read_idx);
            if (space_available >= 2) {
                audio_buffer[write_idx & (BUFFER_SIZE - 1)] = tone_val;
                write_idx++;
                audio_buffer[write_idx & (BUFFER_SIZE - 1)] = tone_val;
                write_idx++;

                if (++count >= 50) { // ~440 Hz
                    tone_val = -tone_val;
                    count = 0;
                }
            }
        }
    }
#else
    // Montamos la MicroSD ANTES de arrancar el Core 1 para evitar interferencias al inicio
    sleep_ms(300);
    FATFS fs;
    FIL fil;
    bool sd_ok = false;
    char song_name[64];

    FRESULT fr = f_mount(&fs, "", 1);
    if (fr == FR_OK) {
        printf("[SD] Tarjeta MicroSD montada correctamente.\n");
        if (find_first_wav(song_name, sizeof(song_name))) {
            if (f_open(&fil, song_name, FA_READ) == FR_OK) {
                printf("[SD] Reproduciendo archivo: %s\n", song_name);
                f_lseek(&fil, 44);
                sd_ok = true;
            }
        } else {
            printf("[SD] No se encontro ningun archivo .wav en la raiz.\n");
        }
    } else {
        printf("[SD] Error al montar MicroSD. Codigo FRESULT: %d\n", fr);
    }

    // Arrancamos el motor de audio en el Core 1 una vez montada la SD
    multicore_launch_core1(core1_audio_task);

    int16_t temp_sd_buf[512];
    UINT bytes_read;

    while (true) {
        check_buttons();

        if (sd_ok && is_playing) {
            uint32_t space_available = BUFFER_SIZE - (write_idx - read_idx);
            if (space_available >= 512) {
                f_read(&fil, temp_sd_buf, sizeof(temp_sd_buf), &bytes_read);
                if (bytes_read == 0) {
                    f_lseek(&fil, 44); // Repetir canción al terminar
                    continue;
                }
                uint32_t samples_read = bytes_read / 2;
                for (uint32_t i = 0; i < samples_read; i++) {
                    audio_buffer[write_idx & (BUFFER_SIZE - 1)] = temp_sd_buf[i];
                    write_idx++;
                }
            }
        }
    }
#endif
}