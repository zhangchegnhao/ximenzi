/************************************************************
 * 版权：2025CIMC Copyright。
 * 文件：main.c
 * 作者: Lingyu Meng
 * 平台: 2025CIMC IHD-V04
 * 版本: Lingyu Meng     2025/2/16     V0.01    original
************************************************************/

/************************* 头文件 *************************/

#include <string.h>
#include "mcu_cimc_gd32f470vet6.h"
#include "oled.h"
#include "bl_core.h"
#include "bl_param.h"

/************************* 宏定义 *************************/

#define TEAM_ID_STR  "2026834095"

/************************ 函数定义 ************************/

/* 将参数区保存的波特率编号转换为实际波特率。 */
static uint32_t bl_baud_code_to_value(uint32_t code)
{
    switch (code) {
        case 0x11U: return 4800U;
        case 0x12U: return 9600U;
        case 0x13U: return 19200U;
        case 0x14U: return 115200U;
        default:    return 0U;
    }
}

/* 从 BootLoader 参数页恢复 APP 当前使用的 RS485 波特率。 */
static void bl_apply_persistent_baud(void)
{
    bl_param_t p;
    uint32_t   baud;

    memcpy(&p, (const void *)BL_PARAM_MAIN_ADDR, sizeof(p));
    if (p.magic != BL_PARAM_MAGIC || p.tail_magic != BL_PARAM_TAIL_MAGIC) {
        /* 主份失效尝试备份 */
        memcpy(&p, (const void *)BL_PARAM_BACKUP_ADDR, sizeof(p));
        if (p.magic != BL_PARAM_MAGIC || p.tail_magic != BL_PARAM_TAIL_MAGIC) {
            return;  /* 都无效 → 用默认 19200 */
        }
    }

    baud = bl_baud_code_to_value(p.app_baud_code);
    if (baud == 0U || baud == 19200U) {
        return;  /* 非法码或本来就是 19200 → 不动 */
    }

    usart_disable(DEBUG_USART);
    usart_baudrate_set(DEBUG_USART, baud);
    usart_enable(DEBUG_USART);
}

int main(void)
{
    systick_config();
    bsp_usart_init();
    /* 串口先按 APP 参数恢复，再初始化显示，保证通信与显示互不干扰。 */
    bl_apply_persistent_baud();

    /* BootLoader 阶段固定显示队伍号和运行状态。 */
    bsp_oled_init();
    OLED_Init();
    OLED_Clear();
    OLED_ShowStr(0, 0, TEAM_ID_STR, 16);
    OLED_ShowStr(0, 2, "Bootloader", 16);

    bootloader_run();

    while(1) {
    }
}

/****************************End*****************************/
