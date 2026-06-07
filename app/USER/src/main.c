/************************* 头文件 *************************/

#include "mcu_cimc_gd32f470vet6.h"
#include "sys_storage.h"
#include "sys_alarm.h"
#include "sys_baudrate.h"
#include "sys_device.h"
#include "sys_ota.h"
#include "bl_partition.h"
#include "ota_uart.h"

/************************ 执行函数 ************************/

int main(void)
{
#ifdef __FIRMWARE_VERSION_DEFINE
    uint32_t fw_ver = 0;
#endif
    /* APP 位于独立分区，启动后先重定位中断向量表。 */
    SCB->VTOR = BL_APP1_START_ADDR;
    __DSB();

    systick_config();
    init_cycle_counter(false);
    delay_ms(200); // Wait download if SWIO be set to GPIO

#ifdef __FIRMWARE_VERSION_DEFINE
    fw_ver = gd32f4xx_firmware_version_get();
#endif /* __FIRMWARE_VERSION_DEFINE */

    bsp_led_init();
    bsp_btn_init();
    bsp_oled_init();
    bsp_gd25qxx_init();
    bsp_usart_all_init();

    /* 串口升级缓存先于中断接收状态启用，避免首次接收时缓冲区未初始化。 */
    ota_uart_reset_state();

    my_printf(DEBUG_USART, "BOOT: start\r\n");

    my_printf(DEBUG_USART, "BOOT: gd30 init...\r\n");
    bsp_gd30ad3344_init();
    my_printf(DEBUG_USART, "BOOT: gd30 done\r\n");

    my_printf(DEBUG_USART, "BOOT: adc init...\r\n");
    bsp_adc_init();
    my_printf(DEBUG_USART, "BOOT: adc done\r\n");

    my_printf(DEBUG_USART, "BOOT: dac init...\r\n");
    bsp_dac_init();
    my_printf(DEBUG_USART, "BOOT: dac done\r\n");

    my_printf(DEBUG_USART, "BOOT: adc1 init...\r\n");
    bsp_adc1_init();
    my_printf(DEBUG_USART, "BOOT: adc1 done\r\n");

    my_printf(DEBUG_USART, "BOOT: rtc init...\r\n");
    bsp_rtc_init();
    my_printf(DEBUG_USART, "BOOT: rtc done\r\n");

    sd_fatfs_init();
    app_btn_init();

    my_printf(DEBUG_USART, "BOOT: oled init...\r\n");
    OLED_Init();
    my_printf(DEBUG_USART, "BOOT: oled done\r\n");

    // test_spi_flash();  /* 调试用，注释以释放 sector 0；持久化区改用 0x000000 起始 */
#if SD_FATFS_DEMO_ENABLE
    sd_fatfs_test();
#else
    my_printf(DEBUG_USART, "BOOT: sd_fatfs_test skipped (SD_FATFS_DEMO_ENABLE=0)\r\n");
#endif

    sys_storage_init();
    sys_alarm_init();
    sys_ota_init();
    /* 按持久化参数恢复 RS485 波特率。 */
    sys_baudrate_apply(sys_device_get_baudrate_code());
    /* 波特率切换后给总线留出稳定时间。 */
    delay_ms(100);

    scheduler_init();
    while(1) {
        scheduler_run();
    }
}

/*********************** printf 重定向 *********************/

#ifdef GD_ECLIPSE_GCC
/* retarget the C library printf function to the USART, in Eclipse GCC environment */
int __io_putchar(int ch)
{
    usart_data_transmit(EVAL_COM0, (uint8_t)ch);
    while(RESET == usart_flag_get(EVAL_COM0, USART_FLAG_TBE));
    return ch;
}
#else
/* retarget the C library printf function to the USART */
int fputc(int ch, FILE *f)
{
    usart_data_transmit(USART0, (uint8_t)ch);
    while(RESET == usart_flag_get(USART0, USART_FLAG_TBE));
    return ch;
}
#endif /* GD_ECLIPSE_GCC */

/****************************End*****************************/
