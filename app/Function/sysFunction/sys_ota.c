/************************************************************
 * 版权：2025CIMC Copyright。
 * 文件：sys_ota.c
 * 作者: Lingyu Meng
 * 平台: 2025CIMC IHD-V04
 * 版本: Lingyu Meng     2025/2/16     V0.01    original
************************************************************/

/************************* 头文件 *************************/

#include "sys_ota.h"
#include <stddef.h>
#include "proto_frame.h"
#include "proto_cmd.h"
#include "sys_device.h"

/************************* 宏定义 *************************/

extern uint32_t get_system_ms(void);

#define SYS_OTA_IDLE_TIMEOUT_MS  100U
#define SYS_OTA_MAGIC_LEN        4U

/* 固件包字节流前 4 字节魔术字。 */
#define SYS_OTA_MAGIC_B0  0x5AU
#define SYS_OTA_MAGIC_B1  0xA5U
#define SYS_OTA_MAGIC_B2  0xC3U
#define SYS_OTA_MAGIC_B3  0x3CU

typedef enum {
    SYS_OTA_STATE_IDLE = 0,
    SYS_OTA_STATE_VERIFYING,
    SYS_OTA_STATE_RESP_PENDING
} sys_ota_state_t;

/************************ 变量定义 ************************/

static sys_ota_state_t s_state         = SYS_OTA_STATE_IDLE;
static uint8_t         s_magic_buf[SYS_OTA_MAGIC_LEN];
static uint16_t        s_magic_filled  = 0U;
static uint32_t        s_rx_count      = 0U;
static uint32_t        s_last_rx_ms    = 0U;
static bool            s_resp_is_ok    = false;

/************************ 函数定义 ************************/

void sys_ota_init(void)
{
    s_state        = SYS_OTA_STATE_IDLE;
    s_magic_filled = 0U;
    s_rx_count     = 0U;
    s_last_rx_ms   = 0U;
    s_resp_is_ok   = false;
}

void sys_ota_request_verify(void)
{
    s_state        = SYS_OTA_STATE_VERIFYING;
    s_magic_filled = 0U;
    s_rx_count     = 0U;
    /* 尚未收到字节时不计空闲超时。 */
    s_last_rx_ms   = get_system_ms();
    s_resp_is_ok   = false;
}

bool sys_ota_is_verifying(void)
{
    return (s_state == SYS_OTA_STATE_VERIFYING);
}

void sys_ota_feed(const uint8_t *data, uint16_t len)
{
    if (s_state != SYS_OTA_STATE_VERIFYING) return;
    if (data == NULL || len == 0U) return;

    for (uint16_t i = 0U; i < len; i++) {
        if (s_magic_filled < SYS_OTA_MAGIC_LEN) {
            s_magic_buf[s_magic_filled++] = data[i];
        }
    }
    s_rx_count   += len;
    s_last_rx_ms  = get_system_ms();
}

void sys_ota_tick(uint32_t now_ms)
{
    if (s_state != SYS_OTA_STATE_VERIFYING) return;
    /* 未接收到固件数据前不进入应答状态。 */
    if (s_rx_count == 0U) return;
    if ((uint32_t)(now_ms - s_last_rx_ms) < SYS_OTA_IDLE_TIMEOUT_MS) return;

    bool magic_ok = (s_magic_filled >= SYS_OTA_MAGIC_LEN)
                 && (s_magic_buf[0] == SYS_OTA_MAGIC_B0)
                 && (s_magic_buf[1] == SYS_OTA_MAGIC_B1)
                 && (s_magic_buf[2] == SYS_OTA_MAGIC_B2)
                 && (s_magic_buf[3] == SYS_OTA_MAGIC_B3);

    s_resp_is_ok = magic_ok;
    s_state      = SYS_OTA_STATE_RESP_PENDING;
}

uint16_t sys_ota_take_pending_response(char *buf, uint16_t buf_size)
{
    if (s_state != SYS_OTA_STATE_RESP_PENDING) return 0U;
    if (buf == NULL || buf_size == 0U) return 0U;

    uint16_t my_id = sys_device_get_id();
    uint16_t len;
    if (s_resp_is_ok) {
        len = proto_build_ok(my_id, CMD_OTA_PREPARE, buf, buf_size);
    } else {
        len = proto_build_err(my_id, CMD_OTA_PREPARE, buf, buf_size);
    }

    /* 应答取走后恢复空闲状态。 */
    s_state        = SYS_OTA_STATE_IDLE;
    s_magic_filled = 0U;
    s_rx_count     = 0U;
    s_resp_is_ok   = false;
    return len;
}

/****************************End*****************************/
