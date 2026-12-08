// Copyright (c) 2026 Boonyakorn Thanpanit
#include "matrix.h"
#include <stdint.h>
#include <string.h>
#include "matrix_const_macros.h"

#include "esp_log.h"
#include "portmacro.h"

#define LOG_LOCAL_LEVEL ESP_LOG_DEBUG
static const char* TAG = "Matrix";

#if USE_MATRIX_BITBANG
#include "driver/gpio.h"
extern const gpio_num_t MATRIX_SER_PINS[SUBMATRIX_PER_COL][3];

#if USE_MATRIX_ASM
uint32_t MATRIX_SER_PINS_BIT[SUBMATRIX_PER_COL][3];

#define DEMUX_A1_PIN (DEMUX_A0_PIN + 1)
#define DEMUX_A2_PIN (DEMUX_A0_PIN + 2)
#else
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/gpio_reg.h"

#define NOP asm volatile("nop")
#define NOP4 \
  NOP;       \
  NOP;       \
  NOP;       \
  NOP;

#define NOP8 \
  NOP4;      \
  NOP4;

#define NOP12 \
  NOP8;       \
  NOP4;

static uint32_t* const GPIO_OUT_REGISTER = (uint32_t*)(GPIO_OUT_REG);
#endif  // defined(USE_MATRIX_ASM) && USE_MATRIX_ASM

void MatrixInit(void) {
  // Initialize GPIO pins for demultiplexer control
  gpio_set_direction(DEMUX_A0_PIN, GPIO_MODE_OUTPUT);
  gpio_set_direction(DEMUX_A1_PIN, GPIO_MODE_OUTPUT);
  gpio_set_direction(DEMUX_A2_PIN, GPIO_MODE_OUTPUT);

  // Initialize GPIO pins for serial data input
  gpio_set_direction(SRCLK_PIN, GPIO_MODE_OUTPUT);
  gpio_set_direction(RCLK_PIN, GPIO_MODE_OUTPUT);
  for (int submatrix_y = 0; submatrix_y < SUBMATRIX_PER_COL; submatrix_y++) {
    for (int i = 0; i < 3; i++) {
      gpio_set_direction(MATRIX_SER_PINS[submatrix_y][i], GPIO_MODE_OUTPUT);
#if USE_MATRIX_ASM
      MATRIX_SER_PINS_BIT[submatrix_y][i] = 1
                                            << MATRIX_SER_PINS[submatrix_y][i];
#endif
    }
  }
}

#if !USE_MATRIX_ASM
void MatrixDraw(const uint8_t*** buffer) {
  static uint8_t subframe = 0;
  // The order of the loops might not be the most performant, but it is the
  // most straightforward to understand, especially when populating the
  // buffer.
  for (int subrow = 0; subrow < 8; subrow++) {
    // Select the subrow using the demultiplexer
    *GPIO_OUT_REGISTER =
        (*GPIO_OUT_REGISTER & DEMUX_BIT_MASK) | (subrow << DEMUX_A0_PIN);
    // gpio_set_level(DEMUX_A0_PIN, (subrow >> 0) & 1);
    // gpio_set_level(DEMUX_A1_PIN, (subrow >> 1) & 1);
    // gpio_set_level(DEMUX_A2_PIN, (subrow >> 2) & 1);

    // uint8_t* pixel = (const uint8_t*)buffer + subrow * (MATRIX_WIDTH * 3);

    // Shift in data for all columns, starting from the last column
    for (int col = MATRIX_WIDTH - 1; col >= 0; col--) {
      for (int submatrix_y = 0; submatrix_y < SUBMATRIX_PER_COL;
           submatrix_y++) {
        // Prepare data to shift into each submatrix row
        const uint8_t* pixel =
            (const uint8_t*)buffer +
            (((submatrix_y << 3) | subrow) * MATRIX_WIDTH + col) * 3;
        for (int i = 0; i < 3; i++) {
          gpio_set_level(MATRIX_SER_PINS[submatrix_y][i], pixel[i] > subframe);
        }
      }

      // NOP8;  // delay for setup time (might not be necessary, but just in
      // case)

      gpio_set_level(SRCLK_PIN, 1);  // Shift data into the shift registers
      // NOP12;                         // Delay for clock high time
      gpio_set_level(SRCLK_PIN, 0);  // No need to delay for hold time, which
                                     // is less than one clock cycle
    }
    // At this point, all data for the current subrow is shifted in.
    gpio_set_level(RCLK_PIN, 1);  // Latch the shifted data to output
    // NOP12;                        // Delay for latch high time
    gpio_set_level(RCLK_PIN, 0);
  }
  subframe = subframe + 1;
  if (subframe == 0xff) {
    subframe = 0;
    // vTaskDelay(1);
  }
}
#endif  // !defined(USE_MATRIX_ASM) || !USE_MATRIX_ASM
#else
#include "driver/spi_master.h"
#include "esp_err.h"

static spi_device_handle_t matrix_spi_handle;

static void MatrixCmd(const uint8_t cmd, bool keep_cs_active) {
  spi_transaction_t t = {.length = 8, .flags = SPI_TRANS_USE_TXDATA};
  if (keep_cs_active) t.flags |= SPI_TRANS_CS_KEEP_ACTIVE;
  t.tx_data[0] = cmd;
  ESP_ERROR_CHECK(spi_device_acquire_bus(matrix_spi_handle, portMAX_DELAY));
  ESP_ERROR_CHECK(spi_device_transmit(matrix_spi_handle, &t));
}

static void MatrixData(const uint8_t* const data, int len,
                       bool do_release_bus) {
  if (!len) return;  // exit if no data
  spi_transaction_t t = {
      .length = len << 3,
      .tx_buffer = data,
  };
  ESP_ERROR_CHECK(spi_device_transmit(matrix_spi_handle, &t));
  if (do_release_bus) spi_device_release_bus(matrix_spi_handle);
}

void MatrixInit(void) {
  spi_bus_config_t buscfg = {
      .miso_io_num = SPI_MISO_PIN,
      .mosi_io_num = SPI_MOSI_PIN,
      .sclk_io_num = SPI_SCLK_PIN,
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
  };
  ESP_LOGD(TAG, "Initializing SPI");
  ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
  ESP_LOGD(TAG, "Successfully initialized SPI");

  spi_device_interface_config_t devcfg = {.command_bits = 8,
                                          .address_bits = 0,
                                          .dummy_bits = 0,
                                          .mode = 0,
                                          .clock_speed_hz = SPI_MASTER_FREQ_8M,
                                          .spics_io_num = SPI_MATRIX_CS_PIN,
                                          .queue_size = 7,
                                          .flags = SPI_DEVICE_NO_DUMMY};
  ESP_LOGD(TAG, "Adding SPI Device");
  esp_err_t err = (spi_bus_add_device(SPI2_HOST, &devcfg, &matrix_spi_handle));
  printf("Err: %d\n", err);
  ESP_LOGD(TAG, "Successfully added SPI Device");
}

void MatrixDraw(const uint8_t*** buffer) {
  MatrixCmd(MATRIX_SPI_CMD_WRITE_BUFFER, true);
  MatrixData((const uint8_t*)buffer, MATRIX_BUFFER_SIZE, true);
}

void MatrixClearScreen() {
  MatrixCmd(MATRIX_SPI_CMD_CLEAR_SCREEN, false);
}

void MatrixSetPixel(matrix_pixel_coord_t coord, matrix_pixel_color_t color) {
  uint8_t data[5];
  memcpy(data, &coord, 2);
  memcpy(data + 2, color.color, 3);
  MatrixCmd(MATRIX_SPI_CMD_SET_PIXEL, true);
  MatrixData(data, 5, true);
}
#endif  // defined(USE_MATRIX_BITBANG) && USE_MATRIX_BITBANG
