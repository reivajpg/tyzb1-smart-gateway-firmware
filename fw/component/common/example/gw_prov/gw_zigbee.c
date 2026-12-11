#include "gw_zigbee.h"

#include <FreeRTOS.h>
#include <task.h>

#include "gpio_api.h"
#include "serial_ex_api.h"

#include "gw_prov_config.h"

static gpio_t s_zb_boot;
static gpio_t s_zb_reset;
static serial_t *s_uart;

/* gpio_write read-modify-writes the port data register; the LED timer writes PA25/PB22
 * on the same ports (gw_led.c), so every write is a critical section. */
static void write_pin(gpio_t *pin, int level)
{
    taskENTER_CRITICAL();
    gpio_write(pin, level);
    taskEXIT_CRITICAL();
}

static void output_pin(gpio_t *pin, PinName name, int level)
{
    gpio_init(pin, name);
    gpio_dir(pin, PIN_OUTPUT);
    gpio_mode(pin, PullNone);
    write_pin(pin, level);
}

int gw_zigbee_open(serial_t *uart)
{
    /* 1. Boot-mode pin high first: normal NCP start (stock order 2c57e8). */
    output_pin(&s_zb_boot, GW_BOARD_ZB_BOOT, 1);
    /* 2. Reset pulse PA28: low, 100 ms, high (stock 2c5724-2c573a). The
     *    KM0 pinmap only gives both pins a weak pull-down; these are now
     *    driven outputs and stay driven for the whole uptime. */
    output_pin(&s_zb_reset, GW_BOARD_ZB_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(GW_BOARD_ZB_RESET_LOW_MS));
    write_pin(&s_zb_reset, 1);

    /* 3. UART0 115200 8N1 with RTS/CTS on PA16/PA17 (flow mode 3 in stock). */
    uart->uart_idx = GW_BOARD_UART_INDEX;
    serial_init(uart, GW_BOARD_UART_TX, GW_BOARD_UART_RX);
    serial_baud(uart, GW_BOARD_ZB_BAUD);
    serial_format(uart, 8, ParityNone, 1);
    serial_rx_fifo_level(uart, FifoLvHalf);
    serial_set_flow_control(uart, FlowControlRTSCTS, GW_BOARD_UART_RTS, GW_BOARD_UART_CTS);
    s_uart = uart;
    return GW_BOARD_ZB_BAUD;
}

int gw_zigbee_reset(int boot_level, int flow)
{
    if (!s_uart)
        return -1;
    write_pin(&s_zb_boot, boot_level ? 1 : 0);
    write_pin(&s_zb_reset, 0);
    vTaskDelay(pdMS_TO_TICKS(GW_BOARD_ZB_RESET_LOW_MS));
    /* The Gecko bootloader samples the boot pin after the reset is released; PB4 keeps
     * boot_level from here on. */
    write_pin(&s_zb_reset, 1);
    if (flow)
        serial_set_flow_control(s_uart, FlowControlRTSCTS, GW_BOARD_UART_RTS, GW_BOARD_UART_CTS);
    else
        serial_set_flow_control(s_uart, FlowControlNone, NC, NC);
    return 0;
}
