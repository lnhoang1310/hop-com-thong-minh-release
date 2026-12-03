#pragma once
/*
 * ota.h - Cập nhật firmware qua mạng (OTA)
 *
 * Ba cách:
 *   1. Web cấu hình (bật AP bằng cách giữ OK 3s) -> mục "Cập nhật firmware" -> chọn file .bin.
 *   2. Lệnh từ hệ thống Edu Food Track trên eft/{id}/cmd:
 *        {"cmd":"ota","job":"<uuid>","version":"1.4.0","url":"https://...","size":1048576,
 *         "sha256":"<hex>","md5":"<hex>"}
 *      Thiết bị báo tiến trình lên eft/{id}/ota (QoS 1, không retain):
 *        {"job":"<uuid>","state":"downloading","progress":45}
 *        {"job":"<uuid>","state":"installing"}
 *        {"job":"<uuid>","state":"success","version":"1.4.0"}      (gửi sau khi khởi động lại)
 *        {"job":"<uuid>","state":"failed","error":"checksum","msg":"..."}
 *      error: busy | bad_request | no_partition | download | http | size | checksum |
 *             invalid_image | version | flash | no_memory | rollback
 *   3. Lệnh cũ {"cmd":"ota","url":"..."} (không có job): vẫn chạy, không báo tiến trình.
 *
 * Kiểm tra trước khi đổi phân vùng khởi động: đúng chip + đúng tên project (header ảnh), đúng version
 * (nếu lệnh có version), đúng size, SHA-256 và MD5 của cả file (nếu lệnh có), checksum ảnh ESP.
 * Bản đang chạy không bị xoá: bản mới không khởi động được thì bootloader quay về bản cũ
 * (CONFIG_APP_ROLLBACK_ENABLE) và thiết bị báo failed/rollback.
 *
 * Cần bảng phân vùng có 2 phân vùng OTA (menuconfig -> Partition Table ->
 * "Two large size OTA partitions", flash 4 MB).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_STATE_IDLE = 0,
    OTA_STATE_RUNNING,
    OTA_STATE_DONE,      /* ghi xong, sắp khởi động lại */
    OTA_STATE_FAILED,
} ota_state_t;

#define OTA_JOB_LEN     48
#define OTA_VERSION_LEN 32
#define OTA_URL_LEN     640

typedef struct {
    char     job[OTA_JOB_LEN];          /* "" = lệnh cũ, không báo tiến trình */
    char     version[OTA_VERSION_LEN];  /* "" = không kiểm tra */
    char     url[OTA_URL_LEN];
    uint32_t size;                      /* byte, 0 = không kiểm tra */
    char     sha256[65];                /* hex, "" = không kiểm tra */
    char     md5[33];                   /* hex, "" = không kiểm tra */
} ota_job_t;

/* Ghi từng phần (dùng cho tải lên qua web). total_size = 0 nếu không biết trước. */
esp_err_t ota_update_begin(size_t total_size, const char *source);
esp_err_t ota_update_write(const void *data, size_t len);
/* Kiểm tra ảnh, đặt phân vùng khởi động, hẹn khởi động lại sau reboot_delay_ms */
esp_err_t ota_update_end(uint32_t reboot_delay_ms);
void      ota_update_abort(const char *reason);

/* Tải firmware theo lệnh từ hệ thống, trong task riêng (không chặn).
 * Lỗi ngay từ đầu (đang bận, thiếu phân vùng...) cũng được báo lên topic ota nếu job có id. */
esp_err_t ota_update_start_job(const ota_job_t *job);
/* Báo lỗi cho một job không chạy được (VD lệnh thiếu trường) */
void      ota_update_report_rejected(const char *job, const char *error, const char *msg);
/* Tải từ URL, không có job (lệnh cũ) */
esp_err_t ota_update_start_url(const char *url);

/* cloud_manager gọi mỗi khi kết nối broker: gửi báo cáo còn treo (VD success sau khi khởi động lại) */
void      ota_update_on_connected(void);

ota_state_t ota_update_state(void);
uint8_t     ota_update_progress(void);       /* 0..100 */
const char *ota_update_message(void);        /* ASCII không dấu, cho OLED */
bool        ota_update_supported(void);      /* có phân vùng OTA để ghi không */
const char *ota_update_running_partition(void);

/* Gọi khi khởi động xong: xác nhận bản đang chạy là tốt (huỷ quay về bản cũ nếu bật rollback),
 * và chuẩn bị báo kết quả job OTA trước đó (nếu có). */
void ota_update_mark_valid(void);

#ifdef __cplusplus
}
#endif