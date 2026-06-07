/************************************************************
 * 版权：2025CIMC Copyright。
 * 文件：sys_ota.h
 * 作者: Lingyu Meng
 * 平台: 2025CIMC IHD-V04
 * 版本: Lingyu Meng     2025/2/16     V0.01    original
************************************************************/

#ifndef SYS_OTA_H
#define SYS_OTA_H

/************************* 头文件 *************************/

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/************************ 函数声明 ************************/

/* 上电初始化，把状态机置为 IDLE。 */
void sys_ota_init(void);

/* 进入固件包魔术字验证状态。 */
void sys_ota_request_verify(void);

/* 查询是否处于验证状态。 */
bool sys_ota_is_verifying(void);

/* 喂入 RS485 接收到的固件原始字节。 */
void sys_ota_feed(const uint8_t *data, uint16_t len);

/* 周期检查接收空闲超时，并生成待发送应答。 */
void sys_ota_tick(uint32_t now_ms);

/* 取出待发送应答 ASCII 帧。 */
uint16_t sys_ota_take_pending_response(char *buf, uint16_t buf_size);

#ifdef __cplusplus
}
#endif

#endif /* SYS_OTA_H */

/****************************End*****************************/
