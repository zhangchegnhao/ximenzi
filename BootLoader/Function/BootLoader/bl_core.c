/************************************************************
 * 版权：2025CIMC Copyright。
 * 文件：bl_core.c
 * 作者: Lingyu Meng
 * 平台: 2025CIMC IHD-V04
 * 版本: Lingyu Meng     2025/2/16     V0.01    original
************************************************************/

/************************* 头文件 *************************/

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "gd32f4xx.h"
#include "bl_core.h"
#include "bl_config.h"
#include "bl_crc32.h"
#include "bl_package.h"
#include "bl_param.h"
#include "mcu_cimc_gd32f470vet6.h"
#include "usart_app.h"
#include "systick.h"
#include "proto_frame.h"
#include "proto_cmd.h"

/************************* 类型定义 ************************/

typedef void (*app_entry_t)(void);

/************************* 宏定义 *************************/

#define BL_UART_RX_SLICE_SIZE        256UL
#define BL_UART_RX_START_TIMEOUT_MS  3000UL
#define BL_UART_RX_END_TIMEOUT_MS    100UL

/* 快速升级入口时序参数。 */
#define BL_FAST_TOTAL_MS             10000UL   /* 10s 倒计时 */
#define BL_FAST_PRINT_STEP_MS        1000UL    /* 每 1s 打印一次（10→1 共 10 行） */
#define BL_FAST_BIN_IDLE_MS          100UL     /* bin 流空闲超时 */
#define BL_FAST_EXEC_WAIT_MS         5000UL    /* 校验通过后等执行升级命令 */
#define BL_QUIET_BOOT_WAIT_MS        5000UL    /* 无升级请求时静默 5s 跳 APP1 */
#define BL_ASCII_FRAME_MIN           PROTO_ASCII_MIN_LEN  /* 26 chars */
#define BL_ASCII_WINDOW              64U                  /* 滑窗大小 */
#define BL_BIN_FLUSH_CHUNK           256U                 /* bin Flash 写块 */
#define BL_FAST_PRE_ERASE_SIZE       (16U * 1024U)        /* 预擦 16KB 下载缓存 */

/************************ 变量定义 ************************/

/* 参数页擦写前的整页缓存。 */
static uint8_t bl_page_cache[BL_PARAM_PAGE_SIZE];

/************************ 函数定义 ************************/

static uint32_t bl_param_calc_crc(const bl_param_t *param)
{
    return bl_crc32_calc((const uint8_t *)param, (uint32_t)offsetof(bl_param_t, param_crc32));
}

static bool bl_wait_fmc_ready(void)
{
    uint32_t timeout = 0x3FFFFFUL;

    while((RESET != fmc_flag_get(FMC_FLAG_BUSY)) && (timeout > 0UL)) {
        timeout--;
    }

    return (timeout > 0UL);
}

static void bl_flash_clear_flags(void)
{
    fmc_flag_clear(FMC_FLAG_END);
    fmc_flag_clear(FMC_FLAG_WPERR);
    fmc_flag_clear(FMC_FLAG_PGSERR);
    fmc_flag_clear(FMC_FLAG_PGMERR);
}

static bool bl_flash_erase_pages(uint32_t start_addr, uint32_t size)
{
    uint32_t page_addr;
    uint32_t end_addr;

    if((size == 0UL) || (start_addr < BL_FLASH_BASE_ADDR)) {
        return false;
    }

    end_addr = start_addr + size - 1UL;
    if(end_addr > BL_FLASH_END_ADDR) {
        return false;
    }

    page_addr = start_addr - (start_addr % BL_FLASH_PAGE_SIZE);
    end_addr = end_addr - (end_addr % BL_FLASH_PAGE_SIZE);

    fmc_unlock();
    bl_flash_clear_flags();

    while(page_addr <= end_addr) {
        fmc_page_erase(page_addr);
        if(!bl_wait_fmc_ready()) {
            fmc_lock();
            return false;
        }
        bl_flash_clear_flags();
        page_addr += BL_FLASH_PAGE_SIZE;
    }

    fmc_lock();
    return true;
}

static bool bl_flash_program_bytes(uint32_t addr, const uint8_t *data, uint32_t size)
{
    uint32_t i;
    uint32_t word_value;

    if((data == NULL) || (size == 0UL)) {
        return false;
    }

    if((addr < BL_FLASH_BASE_ADDR) || ((addr + size - 1UL) > BL_FLASH_END_ADDR)) {
        return false;
    }

    fmc_unlock();
    bl_flash_clear_flags();

    while(((addr & 3UL) == 0UL) && (size >= 4UL)) {
        memcpy(&word_value, data, sizeof(word_value));
        fmc_word_program(addr, word_value);
        if(!bl_wait_fmc_ready()) {
            fmc_lock();
            return false;
        }
        addr += 4UL;
        data += 4UL;
        size -= 4UL;
    }

    for(i = 0UL; i < size; i++) {
        fmc_byte_program(addr + i, data[i]);
        if(!bl_wait_fmc_ready()) {
            fmc_lock();
            return false;
        }
    }

    bl_flash_clear_flags();
    fmc_lock();
    return true;
}

static bool bl_is_app_vector_valid(uint32_t app_base)
{
    uint32_t msp;
    uint32_t reset_handler;

    /*
     * A valid Cortex-M image starts with an SRAM MSP and a reset handler in
     * flash. This catches empty flash (0xFFFFFFFF) before jumping.
     */
    msp = *(volatile uint32_t *)app_base;
    reset_handler = *(volatile uint32_t *)(app_base + 4UL);

    if((msp & 0x2FFE0000UL) != 0x20000000UL) {
        return false;
    }

    if((reset_handler < BL_FLASH_BASE_ADDR) || (reset_handler > BL_FLASH_END_ADDR)) {
        return false;
    }

    return true;
}

static bool bl_is_param_valid(const bl_param_t *param)
{
    uint32_t crc_expect;

    /*
     * Validate both fixed markers and semantic fields before trusting the
     * pending update request. The CRC covers fields before param_crc32.
     */
    if(param->magic != BL_PARAM_MAGIC) {
        return false;
    }
    if(param->tail_magic != BL_PARAM_TAIL_MAGIC) {
        return false;
    }
    if(param->version != BL_PARAM_VERSION) {
        return false;
    }
    if((param->app1_addr != BL_APP1_START_ADDR) || (param->app2_addr != BL_APP2_START_ADDR)) {
        return false;
    }
    if((param->app_size > BL_APP2_SIZE) ||
       ((param->app_size > 0UL) && (bl_package_firmware_size(param->app_size) > BL_APP1_SIZE))) {
        return false;
    }

    crc_expect = bl_param_calc_crc(param);
    if(crc_expect != param->param_crc32) {
        return false;
    }

    return true;
}

static void bl_param_set_default(bl_param_t *param)
{
    memset(param, 0, sizeof(bl_param_t));
    param->magic = BL_PARAM_MAGIC;
    param->version = BL_PARAM_VERSION;
    param->update_flag = BL_UPDATE_FLAG_IDLE;
    param->app1_addr = BL_APP1_START_ADDR;
    param->app2_addr = BL_APP2_START_ADDR;
    param->log_write_index = 0UL;
    param->tail_magic = BL_PARAM_TAIL_MAGIC;
    param->param_crc32 = bl_param_calc_crc(param);
}

static bool bl_commit_param_page(const bl_param_t *param, const bl_log_entry_t *log_entry, bool append_log)
{
    uint32_t log_index;
    uint32_t log_offset;
    const uint8_t *page_ptr;
    bl_param_t main_copy;
    bl_param_t backup_copy;

    /*
     * Flash can only be erased as a page. Preserve log entries and unrelated
     * bytes in RAM, patch both parameter copies, then rewrite the full page.
     */
    memcpy(bl_page_cache, (const void *)BL_PARAM_PAGE_ADDR, BL_PARAM_PAGE_SIZE);

    memcpy(&main_copy, param, sizeof(bl_param_t));
    main_copy.param_crc32 = bl_param_calc_crc(&main_copy);
    memcpy(&backup_copy, &main_copy, sizeof(bl_param_t));

    memcpy(&bl_page_cache[BL_PARAM_MAIN_ADDR - BL_PARAM_PAGE_ADDR], &main_copy, sizeof(bl_param_t));
    memcpy(&bl_page_cache[BL_PARAM_BACKUP_ADDR - BL_PARAM_PAGE_ADDR], &backup_copy, sizeof(bl_param_t));

    if(append_log && (log_entry != NULL)) {
        log_index = main_copy.log_write_index % BL_LOG_ENTRY_COUNT;
        log_offset = (BL_LOG_ADDR - BL_PARAM_PAGE_ADDR) + (log_index * BL_LOG_ENTRY_SIZE);
        memcpy(&bl_page_cache[log_offset], log_entry, sizeof(bl_log_entry_t));
    }

    if(!bl_flash_erase_pages(BL_PARAM_PAGE_ADDR, BL_PARAM_PAGE_SIZE)) {
        return false;
    }

    page_ptr = (const uint8_t *)bl_page_cache;
    return bl_flash_program_bytes(BL_PARAM_PAGE_ADDR, page_ptr, BL_PARAM_PAGE_SIZE);
}

bool bl_commit_param(bl_param_t *param)
{
    bl_param_t repaired;

    /*
     * Commit a normalized parameter block. If the caller passed an incomplete
     * block, keep update metadata but rebuild all fixed fields.
     */
    if(!bl_is_param_valid(param)) {
        bl_param_set_default(&repaired);
        repaired.update_flag = param->update_flag;
        repaired.app_size = param->app_size;
        repaired.app_crc32 = param->app_crc32;
        repaired.last_error = param->last_error;
        *param = repaired;
    }

    param->magic = BL_PARAM_MAGIC;
    param->version = BL_PARAM_VERSION;
    param->app1_addr = BL_APP1_START_ADDR;
    param->app2_addr = BL_APP2_START_ADDR;
    param->tail_magic = BL_PARAM_TAIL_MAGIC;

    return bl_commit_param_page(param, NULL, false);
}

static void bl_log_prepare(bl_log_entry_t *entry, uint32_t seq, uint32_t event_id, uint32_t result,
                           uint32_t value0, uint32_t value1, uint32_t value2)
{
    memset(entry, 0, sizeof(bl_log_entry_t));
    entry->magic = BL_LOG_MAGIC;
    entry->seq = seq;
    entry->event_id = event_id;
    entry->result = result;
    entry->value0 = value0;
    entry->value1 = value1;
    entry->value2 = value2;
    entry->crc32 = bl_crc32_calc((const uint8_t *)entry, (uint32_t)offsetof(bl_log_entry_t, crc32));
}

void bl_log_dump_uart(void)
{
    uint32_t i;
    const bl_log_entry_t *entry;
    uint32_t crc_expect;
    uint32_t valid_count = 0UL;

    my_printf(DEBUG_USART, "BL log dump:\r\n");
    for(i = 0UL; i < BL_LOG_ENTRY_COUNT; i++) {
        entry = (const bl_log_entry_t *)(BL_LOG_ADDR + (i * BL_LOG_ENTRY_SIZE));
        if(entry->magic != BL_LOG_MAGIC) {
            continue;
        }

        crc_expect = bl_crc32_calc((const uint8_t *)entry, (uint32_t)offsetof(bl_log_entry_t, crc32));
        my_printf(DEBUG_USART,
                  "  [%02u] seq=%u event=%u result=%u v0=0x%08X v1=0x%08X v2=0x%08X crc=%s\r\n",
                  i,
                  entry->seq,
                  entry->event_id,
                  entry->result,
                  entry->value0,
                  entry->value1,
                  entry->value2,
                  (crc_expect == entry->crc32) ? "OK" : "BAD");
        valid_count++;
    }

    if(valid_count == 0UL) {
        my_printf(DEBUG_USART, "  <empty>\r\n");
    }
}

static bool bl_copy_flash_region(uint32_t dst_addr, uint32_t dst_size,
                                 uint32_t src_addr, uint32_t src_size,
                                 uint32_t copy_size)
{
    uint8_t buffer[BL_COPY_CHUNK_SIZE];
    uint32_t copied = 0UL;
    uint32_t erase_size;
    uint32_t left;
    uint32_t chunk_size;
    const uint8_t *src;

    if((copy_size == 0UL) || (copy_size > dst_size) || (copy_size > src_size)) {
        return false;
    }

    /*
     * 中文：Flash 按页擦除，但只写入 copy_size 字节；
     *       后面的整包 CRC 会兜底检查 APP1 是否拷贝正确。
     * EN: Erase whole flash pages, then program only copy_size bytes. The
     *     final full-image CRC check catches any bad copy into APP1.
     */
    erase_size = (copy_size + BL_FLASH_PAGE_SIZE - 1UL) & ~(BL_FLASH_PAGE_SIZE - 1UL);
    if(!bl_flash_erase_pages(dst_addr, erase_size)) {
        return false;
    }

    while(copied < copy_size) {
        left = copy_size - copied;
        chunk_size = (left > BL_COPY_CHUNK_SIZE) ? BL_COPY_CHUNK_SIZE : left;
        src = (const uint8_t *)(src_addr + copied);

        /* 中文：通过小 RAM 缓冲在两个 Flash 区域之间搬运数据。
         * EN: Use a small RAM buffer to copy between flash regions.
         */
        memcpy(buffer, src, chunk_size);
        if(!bl_flash_program_bytes(dst_addr + copied, buffer, chunk_size)) {
            return false;
        }
        copied += chunk_size;
    }

    return true;
}

static bool bl_backup_app1(void)
{
    /*
     * 中文：备份整个 APP1，而不只是新固件大小；
     *       即使旧固件比新固件大，回滚也仍然完整。
     * EN: Back up the whole APP1 slot, not only the new image size. Rollback
     *     stays valid even if the previous firmware was larger than the update.
     */
    return bl_copy_flash_region(BL_APP_BACKUP_START_ADDR, BL_APP_BACKUP_SIZE,
                                BL_APP1_START_ADDR, BL_APP1_SIZE,
                                BL_APP1_SIZE);
}

static bool bl_restore_app1_from_backup(void)
{
    return bl_copy_flash_region(BL_APP1_START_ADDR, BL_APP1_SIZE,
                                BL_APP_BACKUP_START_ADDR, BL_APP_BACKUP_SIZE,
                                BL_APP1_SIZE);
}

static bool bl_is_download_package_valid(uint32_t package_size, uint32_t *firmware_addr, uint32_t *firmware_size)
{
    uint32_t image_addr;
    uint32_t image_size;

    if((package_size <= BL_FW_PACKAGE_HEADER_SIZE) || (package_size > BL_DOWNLOAD_SIZE)) {
        return false;
    }

    image_size = bl_package_firmware_size(package_size);
    if((image_size == 0UL) || (image_size > BL_APP1_SIZE)) {
        return false;
    }

    if(!bl_package_magic_match(BL_DOWNLOAD_START_ADDR)) {
        return false;
    }

    image_addr = bl_package_firmware_addr(BL_DOWNLOAD_START_ADDR);
    if(!bl_is_app_vector_valid(image_addr)) {
        return false;
    }

    if(firmware_addr != NULL) {
        *firmware_addr = image_addr;
    }
    if(firmware_size != NULL) {
        *firmware_size = image_size;
    }

    return true;
}

static bool bl_copy_download_to_app1(uint32_t firmware_size)
{
    /* 中文：跳过升级包魔术字，只安装实际固件镜像；随后马上对 APP1 做整包 CRC。
     * EN: Install the received image length; APP1 is CRC-checked immediately after.
     */
    return bl_copy_flash_region(BL_APP1_START_ADDR, BL_APP1_SIZE,
                                bl_package_firmware_addr(BL_DOWNLOAD_START_ADDR),
                                BL_DOWNLOAD_SIZE - BL_FW_PACKAGE_HEADER_SIZE,
                                firmware_size);
}

static uint32_t bl_crc32_flash(uint32_t start_addr, uint32_t size)
{
    return bl_crc32_calc((const uint8_t *)start_addr, size);
}

/* BootLoader 阶段使用轮询方式读取 USART1 字节。 */
static bool bl_uart_read_byte_nb(uint8_t *out)
{
    if (RESET == usart_flag_get(DEBUG_USART, USART_FLAG_RBNE)) {
        return false;
    }
    *out = (uint8_t)usart_data_receive(DEBUG_USART);
    return true;
}

static void bl_rs485_send(const char *data, uint32_t len)
{
    uint32_t i;
    volatile uint32_t d;

    RS485_CS_SET(1);
    /* DE 切换后留出收发器稳定时间。 */
    for (d = 0; d < 2000UL; d++) { (void)d; }

    for (i = 0; i < len; i++) {
        usart_data_transmit(DEBUG_USART, (uint8_t)data[i]);
        while (RESET == usart_flag_get(DEBUG_USART, USART_FLAG_TBE)) { }
    }
    while (RESET == usart_flag_get(DEBUG_USART, USART_FLAG_TC)) { }

    for (d = 0; d < 2000UL; d++) { (void)d; }
    RS485_CS_SET(0);
}

/* 等待固件传输准备命令，同时按协议打印倒计时提示。 */
static bool bl_wait_prepare_with_countdown(uint16_t *out_devid)
{
    char ascii_buf[BL_ASCII_WINDOW];
    uint16_t filled = 0U;
    uint32_t t_start = systick_millis();
    uint32_t next_print_ms = 0U;
    uint8_t  remain_s = 10U;
    uint8_t  byte_in;

    /* 进入命令中断等待流程。 */
    my_printf(DEBUG_USART, "using command to interrupt start Application\r\n");

    while (1) {
        uint32_t elapsed = systick_millis() - t_start;

        if (elapsed >= BL_FAST_TOTAL_MS) {
            return false;
        }

        /* 按秒打印剩余等待时间。 */
        if (elapsed >= next_print_ms && remain_s > 0U) {
            my_printf(DEBUG_USART,
                      "wait for start Application(%us)......\r\n",
                      (unsigned)remain_s);
            next_print_ms += BL_FAST_PRINT_STEP_MS;
            remain_s--;
        }

        /* 非阻塞读字节，并用滑窗方式解析 ASCII 协议帧。 */
        if (bl_uart_read_byte_nb(&byte_in)) {
            if (filled >= BL_ASCII_WINDOW) {
                /* 缓冲满时丢弃最早字节。 */
                for (uint16_t i = 1U; i < BL_ASCII_WINDOW; i++) {
                    ascii_buf[i - 1U] = ascii_buf[i];
                }
                filled = BL_ASCII_WINDOW - 1U;
            }
            ascii_buf[filled++] = (char)byte_in;

            /* 无内容协议帧长度固定，累计到最小长度后尝试解析。 */
            while (filled >= BL_ASCII_FRAME_MIN) {
                ProtoFrame rx;
                int rc = proto_parse(ascii_buf, BL_ASCII_FRAME_MIN, &rx);
                if (rc == PROTO_OK
                    && rx.frame_type == PROTO_TYPE_CMD
                    && rx.cmd_word   == CMD_OTA_PREPARE
                    && rx.payload_len == 0U) {
                    if (out_devid != NULL) {
                        *out_devid = rx.device_id;
                    }
                    return true;
                }
                /* 解析失败时滑动一个字节继续查找帧头。 */
                for (uint16_t i = 1U; i < filled; i++) {
                    ascii_buf[i - 1U] = ascii_buf[i];
                }
                filled--;
            }
        }
    }
}

/* 静默等待固件传输准备命令，用于同一升级会话内的再次传输。 */
static bool bl_wait_prepare_silent(uint32_t timeout_ms, uint16_t *out_devid)
{
    char ascii_buf[BL_ASCII_WINDOW];
    uint16_t filled = 0U;
    uint32_t t_start = systick_millis();
    uint8_t  byte_in;

    while ((systick_millis() - t_start) < timeout_ms) {
        if (!bl_uart_read_byte_nb(&byte_in)) {
            continue;
        }

        if (filled >= BL_ASCII_WINDOW) {
            for (uint16_t i = 1U; i < BL_ASCII_WINDOW; i++) {
                ascii_buf[i - 1U] = ascii_buf[i];
            }
            filled = BL_ASCII_WINDOW - 1U;
        }
        ascii_buf[filled++] = (char)byte_in;

        while (filled >= BL_ASCII_FRAME_MIN) {
            ProtoFrame rx;
            int rc = proto_parse(ascii_buf, BL_ASCII_FRAME_MIN, &rx);
            if (rc == PROTO_OK
                && rx.frame_type == PROTO_TYPE_CMD
                && rx.cmd_word   == CMD_OTA_PREPARE
                && rx.payload_len == 0U) {
                if (out_devid != NULL) {
                    *out_devid = rx.device_id;
                }
                return true;
            }
            for (uint16_t i = 1U; i < filled; i++) {
                ascii_buf[i - 1U] = ascii_buf[i];
            }
            filled--;
        }
    }
    return false;
}

/* 接收 bin 切片到下载区，并检查固件包魔术字。 */
static bool bl_recv_bin_and_check_magic(uint32_t *out_recv_size)
{
    uint8_t  chunk[BL_BIN_FLUSH_CHUNK];
    uint16_t chunk_fill = 0U;
    uint32_t recv = 0U;
    uint8_t  magic4[4];
    uint8_t  byte_in;
    uint32_t last_rx_ms = systick_millis();
    bool     started = false;

    if (out_recv_size != NULL) {
        *out_recv_size = 0U;
    }

    /* 下载区擦除由上层统一安排，此处只负责接收和写入。 */

    while (1) {
        if (bl_uart_read_byte_nb(&byte_in)) {
            if (!started) {
                started = true;
            }
            if (recv < 4UL) {
                magic4[recv] = byte_in;
            }
            chunk[chunk_fill++] = byte_in;
            recv++;
            last_rx_ms = systick_millis();

            if (chunk_fill >= BL_BIN_FLUSH_CHUNK) {
                uint32_t flash_addr = BL_DOWNLOAD_START_ADDR + (recv - chunk_fill);
                if (!bl_flash_program_bytes(flash_addr, chunk, chunk_fill)) {
                    return false;
                }
                chunk_fill = 0U;
            }
            continue;
        }

        if (started && (systick_millis() - last_rx_ms) >= BL_FAST_BIN_IDLE_MS) {
            /* 收尾时写入未满 256 字节的残块。 */
            if (chunk_fill > 0U) {
                uint32_t flash_addr = BL_DOWNLOAD_START_ADDR + (recv - chunk_fill);
                if (!bl_flash_program_bytes(flash_addr, chunk, chunk_fill)) {
                    return false;
                }
                chunk_fill = 0U;
            }
            break;
        }
    }

    if (out_recv_size != NULL) {
        *out_recv_size = recv;
    }

    if (recv < 4UL) {
        return false;
    }

    return (magic4[0] == BL_FW_PACKAGE_MAGIC_BYTE0)
        && (magic4[1] == BL_FW_PACKAGE_MAGIC_BYTE1)
        && (magic4[2] == BL_FW_PACKAGE_MAGIC_BYTE2)
        && (magic4[3] == BL_FW_PACKAGE_MAGIC_BYTE3);
}

/* 等待执行升级命令。 */
static bool bl_wait_execute_cmd(uint32_t timeout_ms, uint16_t *out_devid)
{
    char     ascii_buf[BL_ASCII_WINDOW];
    uint16_t filled = 0U;
    uint32_t t_start = systick_millis();
    uint8_t  byte_in;

    while ((systick_millis() - t_start) < timeout_ms) {
        if (!bl_uart_read_byte_nb(&byte_in)) {
            continue;
        }

        if (filled >= BL_ASCII_WINDOW) {
            for (uint16_t i = 1U; i < BL_ASCII_WINDOW; i++) {
                ascii_buf[i - 1U] = ascii_buf[i];
            }
            filled = BL_ASCII_WINDOW - 1U;
        }
        ascii_buf[filled++] = (char)byte_in;

        /* 执行升级命令为无内容协议帧。 */
        while (filled >= BL_ASCII_FRAME_MIN) {
            ProtoFrame rx;
            int rc = proto_parse(ascii_buf, BL_ASCII_FRAME_MIN, &rx);
            if (rc == PROTO_OK
                && rx.frame_type == PROTO_TYPE_CMD
                && rx.cmd_word   == CMD_OTA_EXECUTE
                && rx.payload_len == 0U) {
                if (out_devid != NULL) {
                    *out_devid = rx.device_id;
                }
                return true;
            }
            /* 解析失败时滑动一个字节继续查找。 */
            for (uint16_t i = 1U; i < filled; i++) {
                ascii_buf[i - 1U] = ascii_buf[i];
            }
            filled--;
        }
    }
    return false;
}

/* 快速升级主流程：
   1. 清除进入标志，防止异常复位后重复停留；
   2. 打印等待信息，并在限定时间内接收准备传输命令；
   3. 接收固件包，校验魔术字后返回 OK 或 ERROR；
   4. 校验通过后等待执行升级命令，随后标记 PENDING 并复位安装。 */
#define BL_FAST_RETRY_WINDOW_MS    60000UL  /* magic 错重试总时长上限 */
#define BL_FAST_RETRY_WAIT_MS      30000UL  /* 单次等待下一个 0x0502 的上限 */

static void bl_handle_fast_upgrade(bl_param_t *param)
{
    uint16_t req_devid = 1U;       /* 默认地址，收到协议帧后更新。 */
    uint16_t exec_devid = 1U;
    char     resp[PROTO_ASCII_MAX_LEN];
    uint16_t resp_len;
    bool     magic_ok = false;
    uint32_t recv_size = 0U;
    uint32_t retry_window_start;

    /* 进入升级流程后先清标志，避免异常复位后重复停留。 */
    param->update_flag = BL_UPDATE_FLAG_IDLE;
    param->last_error  = BL_ERR_NONE;
    (void)bl_commit_param(param);

    /* 预先擦除下载区前部，减少开始接收后的等待时间。 */
    (void)bl_flash_erase_pages(BL_DOWNLOAD_START_ADDR, BL_FAST_PRE_ERASE_SIZE);

    if (!bl_wait_prepare_with_countdown(&req_devid)) {
        /* 等待超时则返回 APP。 */
        return;
    }

    /* 固件包校验失败后允许在同一会话内再次传输。 */
    retry_window_start = systick_millis();
    while (1) {
        recv_size = 0U;
        magic_ok  = bl_recv_bin_and_check_magic(&recv_size);

        if (magic_ok) {
            resp_len = proto_build_ok(req_devid, CMD_OTA_PREPARE, resp, sizeof(resp));
            if (resp_len > 0U) {
                bl_rs485_send(resp, resp_len);
            }
            break;
        }

        /* 校验失败时返回 ERROR，并等待下一次准备传输命令。 */
        resp_len = proto_build_err(req_devid, CMD_OTA_PREPARE, resp, sizeof(resp));
        if (resp_len > 0U) {
            bl_rs485_send(resp, resp_len);
        }

        /* 超过总等待上限则放弃本次升级。 */
        if ((systick_millis() - retry_window_start) >= BL_FAST_RETRY_WINDOW_MS) {
            return;
        }

        /* Flash 不能覆盖写，每次重新接收前都需要擦除目标区域。 */
        (void)bl_flash_erase_pages(BL_DOWNLOAD_START_ADDR, BL_FAST_PRE_ERASE_SIZE);

        /* 等待下一次准备传输命令。 */
        if (!bl_wait_prepare_silent(BL_FAST_RETRY_WAIT_MS, &req_devid)) {
            return;
        }
        /* 收到准备命令后继续接收固件包。 */
    }

    /* 等待执行升级命令。 */
    if (!bl_wait_execute_cmd(BL_FAST_EXEC_WAIT_MS, &exec_devid)) {
        /* 未收到执行命令则保留当前 APP。 */
        return;
    }

    /* 收到执行命令后先返回 OK。 */
    resp_len = proto_build_ok(exec_devid, CMD_OTA_EXECUTE, resp, sizeof(resp));
    if (resp_len > 0U) {
        bl_rs485_send(resp, resp_len);
    }

    /* 标记待安装状态，下一次启动由 PENDING 流程执行搬运。 */
    {
        uint32_t firmware_size = (recv_size > BL_FW_PACKAGE_HEADER_SIZE)
                                 ? (recv_size - BL_FW_PACKAGE_HEADER_SIZE) : 0UL;
        uint32_t firmware_crc  = 0UL;

        if (firmware_size > 0UL) {
            firmware_crc = bl_crc32_calc(
                (const uint8_t *)(BL_DOWNLOAD_START_ADDR + BL_FW_PACKAGE_HEADER_SIZE),
                firmware_size);
        }

        param->update_flag = BL_UPDATE_FLAG_PENDING;
        param->app_size    = recv_size;        /* 固件包总长度。 */
        param->app_crc32   = firmware_crc;
        param->app1_addr   = BL_APP1_START_ADDR;
        param->app2_addr   = BL_APP2_START_ADDR;
        param->last_error  = BL_ERR_NONE;
        (void)bl_commit_param(param);
    }

    /* 复位后进入待安装流程。 */
    NVIC_SystemReset();
    /* 不会执行到这里 */
}

/* 无升级请求时静默等待，然后进入 APP。 */
static void bl_quiet_wait_then_return(void)
{
    uint32_t t_start = systick_millis();
    while ((systick_millis() - t_start) < BL_QUIET_BOOT_WAIT_MS) {
        /* spin */
    }
}

static void bl_jump_to_app(uint32_t app_base)
{
    app_entry_t app_entry;
    uint32_t app_reset_handler;
    uint32_t i;

    /*
     * Leave BootLoader cleanly: stop SysTick, clear all pending/enabled NVIC
     * interrupts, relocate vector table, load APP MSP, then call reset handler.
     */
    __disable_irq();

    SysTick->CTRL = 0UL;
    SysTick->LOAD = 0UL;
    SysTick->VAL = 0UL;

    for(i = 0UL; i < 8UL; i++) {
        NVIC->ICER[i] = 0xFFFFFFFFUL;
        NVIC->ICPR[i] = 0xFFFFFFFFUL;
    }

    __DSB();
    __ISB();

    SCB->VTOR = app_base;
    __set_MSP(*(volatile uint32_t *)app_base);

    app_reset_handler = *(volatile uint32_t *)(app_base + 4UL);
    app_entry = (app_entry_t)app_reset_handler;

    __enable_irq();
    app_entry();
}

void bootloader_run(void)
{
    bl_param_t main_param;
    bl_param_t backup_param;
    bl_param_t working_param;
    bl_log_entry_t log_entry;
    bool main_valid;
    bool backup_valid;
    bool need_repair = false;
    bool app_backup_ready = false;
    bool update_ok;
    uint32_t app_crc;
    uint32_t firmware_addr;
    uint32_t firmware_size;

    /* 读取参数页主备副本，并选择有效副本作为本次启动参数。 */
    memcpy(&main_param, (const void *)BL_PARAM_MAIN_ADDR, sizeof(bl_param_t));
    memcpy(&backup_param, (const void *)BL_PARAM_BACKUP_ADDR, sizeof(bl_param_t));

    main_valid = bl_is_param_valid(&main_param);
    backup_valid = bl_is_param_valid(&backup_param);

    if(main_valid && backup_valid) {
        if(main_param.update_counter >= backup_param.update_counter) {
            working_param = main_param;
        } else {
            working_param = backup_param;
            need_repair = true;
        }
    } else if(main_valid) {
        working_param = main_param;
        need_repair = true;
    } else if(backup_valid) {
        working_param = backup_param;
        need_repair = true;
    } else {  
        bl_param_set_default(&working_param);
        need_repair = true;                  
        working_param.last_error = BL_ERR_PARAM_INVALID;
    }

    if(need_repair) {
        /* 参数页异常时记录恢复日志并重写主备副本。 */
        bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                       BL_LOG_EVENT_PARAM_RECOVER, 1UL, main_valid ? 1UL : 0UL, backup_valid ? 1UL : 0UL,
                       working_param.last_error);
        working_param.log_write_index = (working_param.log_write_index + 1UL) % BL_LOG_ENTRY_COUNT;
        (void)bl_commit_param_page(&working_param, &log_entry, true);
    }

    /* 根据升级标志选择启动路径。 */
    if (working_param.update_flag == BL_UPDATE_FLAG_FAST_UPGRADE) {
        bl_handle_fast_upgrade(&working_param);
        /* 未进入安装流程时，后续跳回当前 APP。 */
    } else if (working_param.update_flag != BL_UPDATE_FLAG_PENDING) {
        bl_quiet_wait_then_return();
    }

    if(working_param.update_flag == BL_UPDATE_FLAG_PENDING) {
        /* 待安装流程：校验下载区、备份当前 APP、搬运固件并做 CRC 校验。 */
        if(!bl_is_download_package_valid(working_param.app_size, &firmware_addr, &firmware_size)) {
            working_param.update_flag = BL_UPDATE_FLAG_FAILED;
            working_param.fail_counter++;
            working_param.last_error = BL_ERR_APP2_INVALID;

            bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                           BL_LOG_EVENT_UPDATE_FAIL, 0UL, BL_ERR_APP2_INVALID, working_param.app_size, 0UL);
            working_param.log_write_index = (working_param.log_write_index + 1UL) % BL_LOG_ENTRY_COUNT;
            (void)bl_commit_param_page(&working_param, &log_entry, true);
            NVIC_SystemReset();
        }

        app_crc = bl_crc32_flash(firmware_addr, firmware_size);
        if(app_crc != working_param.app_crc32) {
            working_param.update_flag = BL_UPDATE_FLAG_FAILED;
            working_param.fail_counter++;
            working_param.last_error = BL_ERR_APP2_INVALID;

            bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                           BL_LOG_EVENT_UPDATE_FAIL, 0UL, BL_ERR_APP2_INVALID,
                           working_param.app_crc32, app_crc);
            working_param.log_write_index = (working_param.log_write_index + 1UL) % BL_LOG_ENTRY_COUNT;
            (void)bl_commit_param_page(&working_param, &log_entry, true);
            NVIC_SystemReset();
        }

        update_ok = true;
        if(bl_is_app_vector_valid(BL_APP1_START_ADDR)) {
            update_ok = bl_backup_app1();
            app_backup_ready = update_ok;
        }

        if(update_ok) {
            update_ok = bl_copy_download_to_app1(firmware_size);
        }

        if(update_ok) {
            app_crc = bl_crc32_flash(BL_APP1_START_ADDR, firmware_size);
            if(app_crc == working_param.app_crc32) {
                working_param.update_flag = BL_UPDATE_FLAG_IDLE;
                working_param.update_counter++;
                working_param.last_error = BL_ERR_NONE;

                bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                               BL_LOG_EVENT_UPDATE_OK, 1UL, firmware_size, working_param.app_crc32, app_crc);
            } else {
                working_param.update_flag = BL_UPDATE_FLAG_FAILED;
                working_param.fail_counter++;
                working_param.last_error = BL_ERR_COPY_FAILED;
                /* 只有本次启动已经完整备份 APP1，才允许回滚恢复。 */
                if(app_backup_ready) {
                    (void)bl_restore_app1_from_backup();
                }

                bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                               BL_LOG_EVENT_UPDATE_FAIL, 0UL, BL_ERR_COPY_FAILED,
                               working_param.app_crc32, app_crc);
            }
        } else {
            working_param.update_flag = BL_UPDATE_FLAG_FAILED;
            working_param.fail_counter++;
            working_param.last_error = BL_ERR_COPY_FAILED;
            /* 避免从空备份区或半写入备份区恢复。 */
            if(app_backup_ready) {
                (void)bl_restore_app1_from_backup();
            }

            bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                           BL_LOG_EVENT_UPDATE_FAIL, 0UL, BL_ERR_COPY_FAILED, 0UL, 0UL);
        }

        working_param.log_write_index = (working_param.log_write_index + 1UL) % BL_LOG_ENTRY_COUNT;
        (void)bl_commit_param_page(&working_param, &log_entry, true);
        NVIC_SystemReset();
    }

    if(bl_is_app_vector_valid(BL_APP1_START_ADDR)) {
        /* 普通启动路径，APP 向量表有效则直接跳转。 */
        my_printf(DEBUG_USART, "BL: jumping to app...\r\n");
        bl_jump_to_app(BL_APP1_START_ADDR);
    }

    bl_log_dump_uart();
    /* 无可运行 APP 时保持在 BootLoader 并记录错误。 */
    working_param.last_error = BL_ERR_APP1_INVALID;
    bl_log_prepare(&log_entry, working_param.update_counter + working_param.fail_counter,
                   BL_LOG_EVENT_JUMP_FAIL, 0UL, BL_ERR_APP1_INVALID, BL_APP1_START_ADDR, 0UL);
    working_param.log_write_index = (working_param.log_write_index + 1UL) % BL_LOG_ENTRY_COUNT;
    (void)bl_commit_param_page(&working_param, &log_entry, true);

    while(1) {
    }
}
