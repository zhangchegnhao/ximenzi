/************************* 头文件 *************************/

#include "proto_dispatch.h"
#include "proto_frame.h"
#include "proto_cmd.h"
#include "sys_device.h"
#include "sys_time.h"
#include "sys_sample.h"
#include "sys_pt100.h"
#include "sys_param.h"
#include "sys_dac.h"
#include "sys_report.h"
#include "sys_alarm.h"
#include "sys_sleep.h"
#include "sys_baudrate.h"
#include "sys_ota.h"
#include "ota_uart.h"
#include "usart_app.h"               /* rs_usart_send for plain-ASCII responses */
#include "mcu_cimc_gd32f470vet6.h"  /* for get_system_ms */

/************************ 函数定义 ************************/

/************************************************************
 * Function :       proto_dispatch
 * Comment  :       解析上位机协议帧并调用业务层生成应答
 * Parameter:       ascii, len, resp_buf, buf_size
 * Return   :       应答 ASCII 字符串长度
 * Author   :       Lingyu Meng
 * Date     :       2025-02-16 V0.01 original
************************************************************/

uint16_t proto_dispatch(const char *ascii, uint16_t len,
                        char *resp_buf, uint16_t buf_size)
{
    ProtoFrame rx;
    uint16_t my_id = sys_device_get_id();
    int parse_rc = proto_parse(ascii, len, &rx);

    /* CRC 或长度字段异常时，若能确认目标设备则返回统一错误帧。 */
    if (parse_rc != PROTO_OK) {
        if (sys_report_is_enabled()) return 0U;
        if (parse_rc == PROTO_ERR_CRC || parse_rc == PROTO_ERR_LEN_FIELD) {
            uint16_t dev_id;
            if (proto_try_get_device_id(ascii, len, &dev_id) == 0
                && (dev_id == PROTO_DEV_BROADCAST || dev_id == my_id)) {
                return proto_build_err(my_id, CMD_ERR_WORD,
                                       resp_buf, buf_size);
            }
        }
        return 0U;
    }

    /* 非本机地址且非广播地址时静默丢弃。 */
    if (rx.device_id != PROTO_DEV_BROADCAST && rx.device_id != my_id)
        return 0U;

    /* 自动上报期间只接收停止命令，避免普通命令打断上报序列。 */
    if (sys_report_is_enabled()
        && !(rx.frame_type == PROTO_TYPE_CMD
             && rx.cmd_word == CMD_AUTO_REPORT_OFF)) {
        return 0U;
    }

    /* 入向帧只接收命令帧和心跳帧。 */
    if (rx.frame_type != PROTO_TYPE_CMD && rx.frame_type != PROTO_TYPE_HB) {
        my_printf(DEBUG_USART,
                  "[K-01] unknown frame type 0x%X devid 0x%X cmd 0x%X\r\n",
                  rx.frame_type, rx.device_id, rx.cmd_word);
        return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
    }

    /* 广播寻址，返回设备心跳帧。 */
    if (rx.frame_type == PROTO_TYPE_HB && rx.cmd_word == CMD_HB_PC_SCAN) {
        return proto_build_hb(my_id, resp_buf, buf_size);
    }

    /* 设备复位命令，先应答再由任务层执行复位。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_REBOOT) {
        uint16_t len_out = proto_build_ok(my_id, CMD_REBOOT, resp_buf, buf_size);
        sys_device_request_reboot();
        return len_out;
    }

    /* 升级请求命令：应答后写入跨复位标志并进入 BootLoader。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_OTA_REQUEST) {
        if (rx.payload_len != 0U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        uint16_t len_out = proto_build_ok(my_id, CMD_OTA_REQUEST,
                                          resp_buf, buf_size);
        /* 跨复位标志在应答发送完成后再写入参数页。 */
        ota_request_fast_upgrade_mark();
        sys_device_request_reboot();
        return len_out;
    }

    /* 准备传输固件：进入魔术字验证状态，后续原始字节由 OTA 模块接管。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_OTA_PREPARE) {
        if (rx.payload_len != 0U) {
            return proto_build_err(my_id, CMD_OTA_PREPARE, resp_buf, buf_size);
        }
        ota_uart_reset_state();
        sys_ota_request_verify();
        return 0U;  /* 等待固件字节接收结束后异步应答 */
    }

    /* 查询固件版本。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_QUERY_FW_VER) {
        uint8_t ver[SYS_DEVICE_FW_VER_LEN];
        sys_device_get_fw_version(ver);
        return proto_build_ack(my_id, CMD_QUERY_FW_VER,
                               ver, SYS_DEVICE_FW_VER_LEN,
                               resp_buf, buf_size);
    }

    /* 查询设备时间，返回 UTC 秒级时间戳。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_GET_TIME) {
        uint32_t ts = sys_time_get_utc_seconds();
        uint8_t payload[4];
        payload[0] = (uint8_t)((ts >> 24) & 0xFFU);
        payload[1] = (uint8_t)((ts >> 16) & 0xFFU);
        payload[2] = (uint8_t)((ts >> 8)  & 0xFFU);
        payload[3] = (uint8_t)(ts & 0xFFU);
        return proto_build_ack(my_id, CMD_GET_TIME,
                               payload, 4U, resp_buf, buf_size);
    }

    /* 设置设备时间，内容为 UTC 秒级时间戳。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_TIME) {
        if (rx.payload_len != 4U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        uint32_t ts = ((uint32_t)rx.payload[0] << 24)
                    | ((uint32_t)rx.payload[1] << 16)
                    | ((uint32_t)rx.payload[2] << 8)
                    |  (uint32_t)rx.payload[3];
        if (sys_time_set_utc_seconds(ts) != 0) {
            return proto_build_err(my_id, CMD_SET_TIME, resp_buf, buf_size);
        }
        return proto_build_ok(my_id, CMD_SET_TIME, resp_buf, buf_size);
    }

    /* 查询当前波特率编号。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_GET_BAUDRATE) {
        uint8_t code = sys_device_get_baudrate_code();
        return proto_build_ack(my_id, CMD_GET_BAUDRATE,
                               &code, 1U, resp_buf, buf_size);
    }

    /* 查询 CH0 数据。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_READ_CH0) {
        uint8_t payload[4];
        proto_pack_float_be(sys_sample_get_ch0(), payload);
        return proto_build_ack(my_id, CMD_READ_CH0,
                               payload, 4U, resp_buf, buf_size);
    }

    /* 查询 CH1 数据。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_READ_CH1) {
        uint8_t payload[4];
        proto_pack_float_be(sys_sample_get_ch1(), payload);
        return proto_build_ack(my_id, CMD_READ_CH1,
                               payload, 4U, resp_buf, buf_size);
    }

    /* 查询 CH2 PT100 温度数据。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_READ_CH2_PT100) {
        uint8_t payload[4];
        proto_pack_float_be(sys_pt100_get_temp(), payload);
        return proto_build_ack(my_id, CMD_READ_CH2_PT100,
                               payload, 4U, resp_buf, buf_size);
    }

    /* 批量读取 CH0/CH1 阈值。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_READ_THRESH_ALL) {
        uint8_t payload[8];
        proto_pack_float_be(sys_param_get_ch0_thresh(), &payload[0]);
        proto_pack_float_be(sys_param_get_ch1_thresh(), &payload[4]);
        return proto_build_ack(my_id, CMD_READ_THRESH_ALL,
                               payload, 8U, resp_buf, buf_size);
    }

    /* 设置 CH0 变比。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_RATIO_CH0) {
        if (rx.payload_len != 4U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        sys_param_set_ch0_ratio(proto_unpack_float_be(rx.payload));
        return proto_build_ok(my_id, CMD_SET_RATIO_CH0, resp_buf, buf_size);
    }

    /* 设置 CH1 变比。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_RATIO_CH1) {
        if (rx.payload_len != 4U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        sys_param_set_ch1_ratio(proto_unpack_float_be(rx.payload));
        return proto_build_ok(my_id, CMD_SET_RATIO_CH1, resp_buf, buf_size);
    }

    /* 读取 CH0 阈值。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_READ_THRESH_CH0) {
        uint8_t payload[4];
        proto_pack_float_be(sys_param_get_ch0_thresh(), payload);
        return proto_build_ack(my_id, CMD_READ_THRESH_CH0,
                               payload, 4U, resp_buf, buf_size);
    }

    /* 写入 CH0 阈值。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_WRITE_THRESH_CH0) {
        if (rx.payload_len != 4U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        sys_param_set_ch0_thresh(proto_unpack_float_be(rx.payload));
        return proto_build_ok(my_id, CMD_WRITE_THRESH_CH0, resp_buf, buf_size);
    }

    /* 读取 CH1 阈值。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_READ_THRESH_CH1) {
        uint8_t payload[4];
        proto_pack_float_be(sys_param_get_ch1_thresh(), payload);
        return proto_build_ack(my_id, CMD_READ_THRESH_CH1,
                               payload, 4U, resp_buf, buf_size);
    }

    /* 写入 CH1 阈值。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_WRITE_THRESH_CH1) {
        if (rx.payload_len != 4U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        sys_param_set_ch1_thresh(proto_unpack_float_be(rx.payload));
        return proto_build_ok(my_id, CMD_WRITE_THRESH_CH1, resp_buf, buf_size);
    }

    /* 设置 DAC 输出原始值。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_DAC) {
        if (rx.payload_len != 2U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        uint16_t raw = ((uint16_t)rx.payload[0] << 8) | rx.payload[1];
        sys_dac_set_raw(raw);
        return proto_build_ok(my_id, CMD_SET_DAC, resp_buf, buf_size);
    }

    /* 设置自动上报时间间隔。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_REPORT_INTV) {
        if (rx.payload_len != 1U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        if (sys_report_set_interval_code(rx.payload[0]) != 0) {
            return proto_build_err(my_id, CMD_SET_REPORT_INTV, resp_buf, buf_size);
        }
        return proto_build_ok(my_id, CMD_SET_REPORT_INTV, resp_buf, buf_size);
    }

    /* 开启自动上报，当前应答帧即为首帧数据。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_AUTO_REPORT_ON) {
        uint32_t now = get_system_ms();
        sys_report_start(now);
        return proto_build_auto_report(my_id,
                                       sys_time_get_utc_seconds(),
                                       sys_sample_get_ch0(),
                                       sys_sample_get_ch1(),
                                       resp_buf, buf_size);
    }

    /* 停止自动上报。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_AUTO_REPORT_OFF) {
        sys_report_stop();
        return proto_build_ok(my_id, CMD_AUTO_REPORT_OFF, resp_buf, buf_size);
    }

    /* 进入低功耗睡眠，唤醒由 RTC 闹钟触发。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SLEEP) {
        uint16_t len_out = proto_build_ok(my_id, CMD_SLEEP, resp_buf, buf_size);
        sys_sleep_request(10U);   /* 应答发完后由 uart_task 触发睡眠 */
        return len_out;
    }

    /* 设置告警上报模式。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_ALARM_REPORT_EN) {
        if (rx.payload_len != 1U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        if (sys_alarm_set_mode(rx.payload[0]) != 0) {
            return proto_build_err(my_id, CMD_ALARM_REPORT_EN, resp_buf, buf_size);
        }
        return proto_build_ok(my_id, CMD_ALARM_REPORT_EN, resp_buf, buf_size);
    }

    /* 查询告警记录，按协议要求直接返回 ASCII 字符串。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_ALARM_QUERY) {
        uint16_t total = sys_alarm_count();
        if (total == 0U) {
            rs_usart_send("empty\n", 6U);
        } else {
            uint16_t n = (total < 10U) ? total : 10U;
            char line[80];
            for (uint16_t i = 0U; i < n; i++) {
                SysAlarmRecord rec;
                /* 按时间倒序输出最近记录。 */
                if (sys_alarm_get_record((uint16_t)(total - 1U - i), &rec) == 0) {
                    uint16_t len = sys_alarm_format_record(&rec, line, sizeof(line));
                    if (len > 0U) rs_usart_send(line, len);
                }
            }
        }
        return 0U;  /* 已直接发送字符串，不再由上层发送帧。 */
    }

    /* 清除告警记录。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_ALARM_CLEAR) {
        sys_alarm_clear_all();
        return proto_build_ok(my_id, CMD_ALARM_CLEAR, resp_buf, buf_size);
    }

    /* 设置波特率，先应答再复位生效。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_BAUDRATE) {
        if (rx.payload_len != 1U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        /* 仅做合法性校验，不立即切换当前串口。 */
        if (sys_baudrate_code_to_value(rx.payload[0]) == 0U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        sys_device_set_baudrate_code(rx.payload[0]); /* 写入持久化参数。 */
        uint16_t len_out = proto_build_ok(my_id, CMD_SET_BAUDRATE,
                                          resp_buf, buf_size);
        sys_device_request_reboot();                 /* 应答发送完成后复位。 */
        return len_out;
    }

    /* 查询设备 ID。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_GET_DEV_ID) {
        uint8_t payload[2];
        payload[0] = (uint8_t)((my_id >> 8) & 0xFFU);
        payload[1] = (uint8_t)(my_id & 0xFFU);
        return proto_build_ack(my_id, CMD_GET_DEV_ID,
                               payload, 2U, resp_buf, buf_size);
    }

    /* 设置设备 ID。非法 ID 按协议静默丢弃，合法 ID 使用新地址应答。 */
    if (rx.frame_type == PROTO_TYPE_CMD && rx.cmd_word == CMD_SET_DEV_ID) {
        if (rx.payload_len != 2U) {
            return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
        }
        uint16_t new_id = ((uint16_t)rx.payload[0] << 8) | rx.payload[1];
        if (new_id == 0x0000U || new_id == PROTO_DEV_BROADCAST) {
            return 0U;  /* 非法 ID 不应答。 */
        }
        sys_device_set_id(new_id);
        return proto_build_ok(new_id, CMD_SET_DEV_ID, resp_buf, buf_size);
    }

    /* 未实现命令统一返回错误帧。 */
    my_printf(DEBUG_USART,
              "[K-03] illegal cmd 0x%X type 0x%X devid 0x%X\r\n",
              rx.cmd_word, rx.frame_type, rx.device_id);
    return proto_build_err(my_id, CMD_ERR_WORD, resp_buf, buf_size);
}

/****************************End*****************************/
