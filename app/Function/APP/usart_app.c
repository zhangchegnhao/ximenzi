/************************************************************
 * 版权：2025CIMC Copyright。
 * 文件：usart_app.c
 * 作者: Lingyu Meng
 * 平台: 2025CIMC IHD-V04
 * 版本: Lingyu Meng     2025/2/16     V0.01    original
************************************************************/

/************************* 头文件 *************************/

#include "mcu_cimc_gd32f470vet6.h"
#include "proto_dispatch.h"
#include "proto_frame.h"
#include "sys_device.h"
#include "sys_report.h"
#include "sys_time.h"
#include "sys_sample.h"
#include "sys_alarm.h"
#include "sys_sleep.h"
#include "sys_ota.h"
#include "oled_app.h"
#include "ota_uart.h"

/************************* 宏定义 *************************/

#define RS_RESP_BUF_SIZE  (PROTO_ASCII_MAX_LEN)

/************************ 变量定义 ************************/

__IO uint16_t tx_count = 0;
__IO uint8_t rx_flag = 0;
uint8_t uart_dma_buffer[512] = {0};

volatile uint8_t  rs_rx_flag = 0;
volatile uint16_t rs_rx_len  = 0;
extern uint8_t rs_rxbuffer[AUX_USART_RXBUFFER_SIZE];

/************************ 函数定义 ************************/

int my_printf(uint32_t usart_periph, const char *format, ...)
{
    char buffer[512];
    va_list arg;
    int len;
    // Initialize variable argument list.
    va_start(arg, format);
    len = vsnprintf(buffer, sizeof(buffer), format, arg);
    va_end(arg);
    
    for(tx_count = 0; tx_count < len; tx_count++){
        usart_data_transmit(usart_periph, buffer[tx_count]);
        while(RESET == usart_flag_get(usart_periph, USART_FLAG_TBE));
    }
    
    return len;
}

void rs_usart_send(const char *str, uint16_t len)
{
    RS485_CS_SET(1);
    /* RS485 DE 切换后给收发器留稳定时间，避免连续两次发送时第一字节被吞 */
    delay_us(50);

    for (uint16_t i = 0; i < len; i++) {
        usart_data_transmit(RS232_RS485_USART, (uint8_t)str[i]);
        while (RESET == usart_flag_get(RS232_RS485_USART, USART_FLAG_TBE));
    }
    while (RESET == usart_flag_get(RS232_RS485_USART, USART_FLAG_TC));

    /* 拉低 CS 前再给一点保留，确保最后一位完整推出总线 */
    delay_us(50);
    RS485_CS_SET(0);
}

void uart_task(void)
{
    /* 上电或复位后发送一次设备心跳。 */
    if (sys_device_startup_hb_pending()) {
        sys_device_clear_startup_hb();
        char hb_buf[PROTO_ASCII_MIN_LEN + 1U];
        uint16_t hb_len = proto_build_hb(sys_device_get_id(), hb_buf, sizeof(hb_buf));
        if (hb_len > 0U) {
            rs_usart_send(hb_buf, hb_len);
        }
    }

    if (rx_flag) {
        my_printf(DEBUG_USART, "%s", uart_dma_buffer);
        memset(uart_dma_buffer, 0, sizeof(uart_dma_buffer));
        rx_flag = 0;
    }

    if (rs_rx_flag) {
        uint16_t len = rs_rx_len;
        rs_rx_flag = 0;
        rs_rx_len  = 0;

        char resp[RS_RESP_BUF_SIZE];
        uint16_t resp_len = proto_dispatch((const char *)rs_rxbuffer, len,
                                           resp, sizeof(resp));
        if (resp_len > 0U) {
            rs_usart_send(resp, resp_len);
        }

        memset(rs_rxbuffer, 0, len);

        /* 若本次命令请求进入 BootLoader，则在应答发送完成后写参数页标志。 */
        if (ota_apply_fast_upgrade_mark_if_pending()) {
            oled_show_bootloader_screen();
        }

        /* 延迟动作必须在应答完整发送后执行。 */
        sys_device_reboot_if_pending();
        sys_sleep_execute_if_pending();
    }

    /* 自动上报周期检查，首帧由命令应答返回。 */
    {
        uint32_t now = get_system_ms();
        if (sys_report_should_send(now)) {
            char rpt[RS_RESP_BUF_SIZE];
            uint16_t rpt_len = proto_build_auto_report(
                sys_device_get_id(),
                sys_time_get_utc_seconds(),
                sys_sample_get_ch0(),
                sys_sample_get_ch1(),
                rpt, sizeof(rpt));
            if (rpt_len > 0U) {
                rs_usart_send(rpt, rpt_len);
                sys_report_mark_sent(now);
            }
        }
    }

    /* 告警阈值检查，仅在越限上升沿记录。 */
    sys_alarm_tick();

    /* 固件传输准备阶段由魔术字验证状态机先接管串口字节流。 */
    {
        uint32_t ota_now = get_system_ms();
        sys_ota_tick(ota_now);
        char ota_resp[RS_RESP_BUF_SIZE];
        uint16_t ota_resp_len = sys_ota_take_pending_response(ota_resp,
                                                              sizeof(ota_resp));
        if (ota_resp_len > 0U) {
            rs_usart_send(ota_resp, ota_resp_len);
        }
    }

    /* 普通升级流处理。 */
    ota_uart_task();
}

/****************************End*****************************/
