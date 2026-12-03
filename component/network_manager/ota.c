/*
 * ota.c - Ghi firmware mới vào phân vùng OTA còn trống, báo tiến trình cho hệ thống
 */
#include "ota.h"
#include "cloud_manager.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_rom_md5.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
#include "mbedtls/sha256.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "OTA";

/* Phần đầu file .bin: header ảnh + header segment đầu + mô tả ứng dụng (tên project, phiên bản) */
#define HDR_LEN (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

#define NVS_NS        "ota_job"     /* job đang chờ báo kết quả sau khi khởi động lại */
#define REPORT_STEP   10            /* báo downloading mỗi 10 % */
#define REPORT_MIN_US (2 * 1000000LL)

static volatile ota_state_t s_state;
static esp_ota_handle_t s_handle;
static const esp_partition_t *s_part;
static size_t s_total, s_written;
static uint8_t s_hdr[HDR_LEN];
static bool s_hdr_checked;
static char s_msg[24] = "";

static ota_job_t s_job;             /* job đang chạy (s_job.job rỗng = không báo tiến trình) */
static mbedtls_sha256_context s_sha;
static md5_context_t s_md5;
static bool s_hash_on;
static const char *s_fail_code;     /* mã lỗi gửi lên hệ thống khi thất bại */
static int s_last_pct = -1;
static int64_t s_last_report_us;

/* Báo cáo cuối (success/failed) chưa gửi được vì đang mất kết nối */
static char *s_pending;
static bool s_pending_from_nvs;     /* xoá job trong NVS sau khi gửi được */
static SemaphoreHandle_t s_lock;

static void set_msg(const char *m)
{
    strlcpy(s_msg, m, sizeof(s_msg));
}

ota_state_t ota_update_state(void)    { return s_state; }
const char *ota_update_message(void)  { return s_msg; }

uint8_t ota_update_progress(void)
{
    if (s_state == OTA_STATE_DONE) return 100;
    if (!s_total) return 0;
    size_t p = s_written * 100 / s_total;
    return (uint8_t)(p > 99 ? 99 : p);
}

bool ota_update_supported(void)
{
    return esp_ota_get_next_update_partition(NULL) != NULL;
}

const char *ota_update_running_partition(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    return p ? p->label : "?";
}

/* ------------------------- báo cáo lên eft/{id}/ota ------------------------- */
static void lock(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    if (s_lock) xSemaphoreGive(s_lock);
}

/* progress < 0: không có trường progress; các chuỗi NULL/"" thì bỏ trường */
static char *build_report(const char *job, const char *state, int progress, const char *version,
                          const char *error, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "job", job);
    cJSON_AddStringToObject(o, "state", state);
    if (progress >= 0) cJSON_AddNumberToObject(o, "progress", progress);
    if (version && version[0]) cJSON_AddStringToObject(o, "version", version);
    if (error && error[0]) cJSON_AddStringToObject(o, "error", error);
    if (msg && msg[0]) cJSON_AddStringToObject(o, "msg", msg);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

static void nvs_clear_job(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* Báo cáo trung gian (downloading/installing): mất kết nối thì bỏ, không sao */
static void report_progress(const char *state, int progress)
{
    if (!s_job.job[0]) return;
    char *js = build_report(s_job.job, state, progress, NULL, NULL, NULL);
    if (js) cloud_manager_publish_ota(js);
}

/* Báo cáo cuối: chưa gửi được thì giữ lại, gửi khi kết nối lại */
static void report_final(char *js, bool from_nvs)
{
    if (!js) return;
    lock();
    char *copy = strdup(js);
    if (cloud_manager_publish_ota(js) == ESP_OK) {
        free(copy);
        if (from_nvs) nvs_clear_job();
    } else if (copy) {
        free(s_pending);
        s_pending = copy;
        s_pending_from_nvs = from_nvs;
        ESP_LOGW(TAG, "Chưa gửi được kết quả OTA, sẽ gửi khi kết nối lại");
    }
    unlock();
}

void ota_update_on_connected(void)
{
    lock();
    char *js = s_pending;
    bool from_nvs = s_pending_from_nvs;
    s_pending = NULL;
    unlock();
    if (js) {
        ESP_LOGI(TAG, "Gửi kết quả OTA còn treo: %s", js);
        report_final(js, from_nvs);
    }
}

void ota_update_report_rejected(const char *job, const char *error, const char *msg)
{
    if (!job || !job[0]) return;
    ESP_LOGW(TAG, "Từ chối job %s: %s (%s)", job, error, msg ? msg : "");
    report_final(build_report(job, "failed", -1, NULL, error, msg), false);
}

void ota_update_mark_valid(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "Firmware mới khởi động tốt -> giữ lại (huỷ quay về bản cũ)");
    }
    const esp_app_desc_t *d = esp_app_get_description();
    ESP_LOGI(TAG, "Đang chạy %s v%s trên phân vùng %s%s", d->project_name, d->version,
             run ? run->label : "?", ota_update_supported() ? "" : " (KHÔNG có phân vùng OTA)");

    /* Job OTA trước khi khởi động lại: đang chạy đúng version mong đợi -> success, khác -> rollback */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    char job[OTA_JOB_LEN] = "", ver[OTA_VERSION_LEN] = "";
    size_t l1 = sizeof(job), l2 = sizeof(ver);
    esp_err_t e1 = nvs_get_str(h, "job", job, &l1);
    if (nvs_get_str(h, "ver", ver, &l2) != ESP_OK) ver[0] = '\0';
    nvs_close(h);
    if (e1 != ESP_OK || !job[0]) return;

    char *js;
    if (!ver[0] || strcmp(ver, d->version) == 0) {
        ESP_LOGI(TAG, "Job %s: cập nhật thành công lên v%s", job, d->version);
        js = build_report(job, "success", -1, d->version, NULL, NULL);
    } else {
        ESP_LOGE(TAG, "Job %s: mong đợi v%s nhưng đang chạy v%s (đã quay về bản cũ)", job, ver, d->version);
        char m[96];
        snprintf(m, sizeof(m), "firmware moi khong khoi dong duoc, dang chay lai v%s", d->version);
        js = build_report(job, "failed", -1, d->version, "rollback", m);
    }
    lock();
    free(s_pending);
    s_pending = js;
    s_pending_from_nvs = true;
    unlock();
}

/* ------------------------- ghi firmware ------------------------- */
static void fail_code(const char *code, const char *log_reason, const char *oled_msg)
{
    ESP_LOGE(TAG, "Cập nhật thất bại: %s", log_reason);
    if (s_handle) {
        esp_ota_abort(s_handle);
        s_handle = 0;
    }
    if (s_hash_on) {
        mbedtls_sha256_free(&s_sha);
        s_hash_on = false;
    }
    set_msg(oled_msg);
    s_state = OTA_STATE_FAILED;
    if (!s_fail_code) s_fail_code = code;
    if (s_job.job[0]) {
        report_final(build_report(s_job.job, "failed", -1, NULL, s_fail_code, log_reason), false);
        s_job.job[0] = '\0';         /* chỉ báo một lần */
    }
}

static void fail(const char *log_reason, const char *oled_msg)
{
    fail_code("flash", log_reason, oled_msg);
}

static esp_err_t begin_internal(size_t total_size, const char *source)
{
    if (s_state == OTA_STATE_RUNNING || s_state == OTA_STATE_DONE) return ESP_ERR_INVALID_STATE;
    s_fail_code = NULL;
    s_part = esp_ota_get_next_update_partition(NULL);
    if (!s_part) {
        fail_code("no_partition", "không có phân vùng OTA (đổi Partition Table trong menuconfig)",
                  "Khong co phan vung");
        return ESP_ERR_NOT_FOUND;
    }
    if (total_size > s_part->size) {
        fail_code("size", "file lớn hơn phân vùng OTA", "File qua lon");
        return ESP_ERR_INVALID_SIZE;
    }
    s_total = total_size;
    s_written = 0;
    s_hdr_checked = false;
    s_handle = 0;
    s_last_pct = -1;
    s_last_report_us = 0;
    s_state = OTA_STATE_RUNNING;
    set_msg("Dang cap nhat");
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
    esp_rom_md5_init(&s_md5);
    s_hash_on = true;
    esp_err_t err = esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_handle);
    if (err != ESP_OK) {
        fail(esp_err_to_name(err), "Loi bat dau OTA");
        return err;
    }
    ESP_LOGI(TAG, "Bắt đầu cập nhật (%s), %u byte -> phân vùng %s", source ? source : "?",
             (unsigned)total_size, s_part->label);
    return ESP_OK;
}

esp_err_t ota_update_begin(size_t total_size, const char *source)
{
    if (s_state == OTA_STATE_RUNNING || s_state == OTA_STATE_DONE) return ESP_ERR_INVALID_STATE;
    memset(&s_job, 0, sizeof(s_job));      /* tải lên qua web: không có job */
    return begin_internal(total_size, source);
}

/* Kiểm tra phần đầu file: đúng định dạng ảnh ESP, đúng chip, đúng tên project, đúng version */
static esp_err_t check_header(void)
{
    const esp_image_header_t *ih = (const esp_image_header_t *)s_hdr;
    const esp_app_desc_t *nd = (const esp_app_desc_t *)(s_hdr + sizeof(esp_image_header_t) +
                                                       sizeof(esp_image_segment_header_t));
    const esp_app_desc_t *cur = esp_app_get_description();
    if (ih->magic != ESP_IMAGE_HEADER_MAGIC) {
        fail_code("invalid_image", "không phải file firmware ESP (.bin)", "Sai dinh dang file");
        return ESP_ERR_INVALID_ARG;
    }
    if (ih->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        fail_code("invalid_image", "firmware build cho chip khác", "Sai loai chip");
        return ESP_ERR_INVALID_ARG;
    }
    if (nd->magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(nd->project_name, cur->project_name, sizeof(nd->project_name)) != 0) {
        ESP_LOGE(TAG, "File là project '%.32s', thiết bị là '%s'", nd->project_name, cur->project_name);
        fail_code("invalid_image", "file khong phai firmware hop com thong minh", "Sai firmware");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_job.version[0] && strncmp(nd->version, s_job.version, sizeof(nd->version)) != 0) {
        char m[96];
        snprintf(m, sizeof(m), "file la v%.32s, lenh yeu cau v%.31s", nd->version, s_job.version);
        fail_code("version", m, "Sai phien ban");
        return ESP_ERR_INVALID_VERSION;
    }
    ESP_LOGI(TAG, "Firmware mới: %.32s v%.32s (đang chạy v%s)", nd->project_name, nd->version, cur->version);
    return ESP_OK;
}

esp_err_t ota_update_write(const void *data, size_t len)
{
    if (s_state != OTA_STATE_RUNNING) return ESP_ERR_INVALID_STATE;
    const uint8_t *p = data;
    if (!s_hdr_checked) {
        size_t need = HDR_LEN - s_written;
        size_t n = len < need ? len : need;
        memcpy(s_hdr + s_written, p, n);
        if (s_written + n >= HDR_LEN) {
            if (check_header() != ESP_OK) return ESP_ERR_INVALID_ARG;
            s_hdr_checked = true;
        }
    }
    if (s_part && s_written + len > s_part->size) {
        fail_code("size", "vượt kích thước phân vùng", "File qua lon");
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t err = esp_ota_write(s_handle, p, len);
    if (err != ESP_OK) {
        fail(esp_err_to_name(err), "Loi ghi flash");
        return err;
    }
    if (s_hash_on) {
        mbedtls_sha256_update(&s_sha, p, len);
        esp_rom_md5_update(&s_md5, p, len);
    }
    s_written += len;
    set_msg("Dang cap nhat");

    /* Báo tiến trình mỗi 10 % (và cách nhau >= 2 s) */
    if (s_job.job[0] && s_total) {
        int pct = (int)(s_written * 100 / s_total);
        if (pct > 99) pct = 99;
        int64_t now = esp_timer_get_time();
        if (s_last_pct < 0 || (pct / REPORT_STEP > s_last_pct / REPORT_STEP &&
                               now - s_last_report_us >= REPORT_MIN_US)) {
            s_last_pct = pct;
            s_last_report_us = now;
            report_progress("downloading", pct);
        }
    }
    return ESP_OK;
}

static void to_hex(const uint8_t *in, size_t n, char *out)
{
    static const char *hx = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[in[i] >> 4];
        out[2 * i + 1] = hx[in[i] & 15];
    }
    out[2 * n] = '\0';
}

/* So sánh SHA-256 / MD5 của cả file với giá trị trong lệnh */
static esp_err_t check_digest(void)
{
    uint8_t sha[32], md5[ESP_ROM_MD5_DIGEST_LEN];
    char sha_hex[65], md5_hex[33];
    mbedtls_sha256_finish(&s_sha, sha);
    mbedtls_sha256_free(&s_sha);
    esp_rom_md5_final(md5, &s_md5);
    s_hash_on = false;
    to_hex(sha, sizeof(sha), sha_hex);
    to_hex(md5, sizeof(md5), md5_hex);
    ESP_LOGI(TAG, "SHA-256 %s, MD5 %s", sha_hex, md5_hex);
    if (s_job.sha256[0] && strcasecmp(s_job.sha256, sha_hex) != 0) {
        ESP_LOGE(TAG, "SHA-256 mong đợi %s", s_job.sha256);
        fail_code("checksum", "sha256 khong khop", "Sai checksum");
        return ESP_ERR_INVALID_CRC;
    }
    if (s_job.md5[0] && strcasecmp(s_job.md5, md5_hex) != 0) {
        ESP_LOGE(TAG, "MD5 mong đợi %s", s_job.md5);
        fail_code("checksum", "md5 khong khop", "Sai checksum");
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

static void reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS((uint32_t)(uintptr_t)arg));
    ESP_LOGW(TAG, "Khởi động lại vào firmware mới");
    esp_restart();
}

esp_err_t ota_update_end(uint32_t reboot_delay_ms)
{
    if (s_state != OTA_STATE_RUNNING) return ESP_ERR_INVALID_STATE;
    if (!s_hdr_checked) {
        fail_code("invalid_image", "file quá ngắn", "File qua ngan");
        return ESP_ERR_INVALID_SIZE;
    }
    if (s_total && s_written != s_total) {
        fail_code("size", "nhận thiếu dữ liệu", "Thieu du lieu");
        return ESP_ERR_INVALID_SIZE;
    }
    if (s_job.size && s_written != s_job.size) {
        char m[80];
        snprintf(m, sizeof(m), "nhan %u byte, lenh ghi %u byte", (unsigned)s_written, (unsigned)s_job.size);
        fail_code("size", m, "Sai kich thuoc");
        return ESP_ERR_INVALID_SIZE;
    }
    report_progress("installing", -1);
    set_msg("Dang kiem tra");
    if (check_digest() != ESP_OK) return ESP_ERR_INVALID_CRC;
    esp_err_t err = esp_ota_end(s_handle);     /* kiểm tra checksum / SHA256 của ảnh ESP */
    s_handle = 0;
    if (err != ESP_OK) {
        fail_code(err == ESP_ERR_OTA_VALIDATE_FAILED ? "invalid_image" : "flash",
                  err == ESP_ERR_OTA_VALIDATE_FAILED ? "ảnh firmware hỏng" : esp_err_to_name(err), "File hong");
        return err;
    }

    /* Lưu job trước khi đổi phân vùng: khởi động lại xong mới báo success (hoặc rollback) */
    if (s_job.job[0]) {
        nvs_handle_t h;
        esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
        if (e == ESP_OK) {
            nvs_set_str(h, "job", s_job.job);
            nvs_set_str(h, "ver", s_job.version);
            e = nvs_commit(h);
            nvs_close(h);
        }
        if (e != ESP_OK) ESP_LOGW(TAG, "Không lưu được job vào NVS (%s)", esp_err_to_name(e));
    }

    err = esp_ota_set_boot_partition(s_part);
    if (err != ESP_OK) {
        if (s_job.job[0]) nvs_clear_job();
        fail(esp_err_to_name(err), "Loi dat phan vung");
        return err;
    }
    s_state = OTA_STATE_DONE;
    set_msg("Xong! Khoi dong lai");
    ESP_LOGI(TAG, "Ghi xong %u byte vào %s", (unsigned)s_written, s_part->label);
    xTaskCreate(reboot_task, "ota_reboot", 2048, (void *)(uintptr_t)reboot_delay_ms, 5, NULL);
    return ESP_OK;
}

void ota_update_abort(const char *reason)
{
    if (s_state == OTA_STATE_RUNNING) fail_code("download", reason ? reason : "huỷ", "Da huy cap nhat");
}

/* ------------------------- tải từ URL ------------------------- */
static bool is_redirect(int code)
{
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}

static void url_task(void *arg)
{
    (void)arg;
    esp_http_client_config_t cfg = {
        .url = s_job.url,
        .timeout_ms = 20000,
        .buffer_size = 4096,          /* GitHub trả header dài (Location ~700 ký tự) */
        .buffer_size_tx = 2048,       /* URL có chữ ký có thể dài */
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* chỉ dùng khi URL là https */
        .max_redirection_count = 5,
    };
    char *buf = malloc(2048);
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!buf || !c) {
        fail_code("no_memory", "het bo nho", "Het bo nho");
        goto out;
    }
    report_progress("downloading", 0);

    /* Mở URL; gặp chuyển hướng (GitHub Release -> máy chủ chứa file) thì đi theo, tối đa 5 lần */
    int64_t len = -1;
    int code = 0;
    for (int hop = 0; hop <= 5; hop++) {
        esp_err_t err = esp_http_client_open(c, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Không mở được URL: %s", esp_err_to_name(err));
            fail_code("download", "khong mo duoc URL (sai dia chi, khong co Internet hoac loi TLS)",
                      "Khong tai duoc file");
            goto out;
        }
        len = esp_http_client_fetch_headers(c);
        code = esp_http_client_get_status_code(c);
        if (!is_redirect(code)) break;
        if (hop == 5) break;
        ESP_LOGI(TAG, "Chuyển hướng (%d) -> đi theo", code);
        esp_http_client_flush_response(c, NULL);
        esp_http_client_set_redirection(c);
        esp_http_client_close(c);
    }
    if (code != 200) {
        char m[80];
        snprintf(m, sizeof(m), "may chu tra ma HTTP %d%s", code,
                 code == 403 ? " (link het han hoac sai chu ky)" : code == 404 ? " (khong thay file)" : "");
        fail_code("http", m, code == 404 ? "Khong thay file (404)" : "Loi tai file");
        goto out;
    }
    if (s_job.size && len > 0 && (uint64_t)len != s_job.size) {
        char m[80];
        snprintf(m, sizeof(m), "may chu gui %lld byte, lenh ghi %u byte", (long long)len, (unsigned)s_job.size);
        fail_code("size", m, "Sai kich thuoc");
        goto out;
    }
    size_t total = len > 0 ? (size_t)len : s_job.size;
    s_state = OTA_STATE_IDLE;     /* cho phép begin */
    if (begin_internal(total, "url") != ESP_OK) goto out;
    while (1) {
        int r = esp_http_client_read(c, buf, 2048);
        if (r < 0) {
            fail_code("download", "mat ket noi khi tai", "Mat ket noi");
            goto out;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(c)) break;
            if (len <= 0) break;        /* không biết độ dài -> coi như hết */
            fail_code("download", "tai khong het file", "Thieu du lieu");
            goto out;
        }
        if (ota_update_write(buf, (size_t)r) != ESP_OK) goto out;
    }
    ota_update_end(1500);
out:
    if (c) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    free(buf);
    vTaskDelete(NULL);
}

static bool is_hex(const char *s, size_t n)
{
    if (strlen(s) != n) return false;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))) return false;
    }
    return true;
}

esp_err_t ota_update_start_job(const ota_job_t *job)
{
    if (!job) return ESP_ERR_INVALID_ARG;
    if (s_state == OTA_STATE_RUNNING || s_state == OTA_STATE_DONE) {
        ota_update_report_rejected(job->job, "busy", "dang cap nhat firmware khac");
        return ESP_ERR_INVALID_STATE;
    }
    if (strncmp(job->url, "http://", 7) != 0 && strncmp(job->url, "https://", 8) != 0) {
        ota_update_report_rejected(job->job, "bad_request", "url khong hop le");
        return ESP_ERR_INVALID_ARG;
    }
    if ((job->sha256[0] && !is_hex(job->sha256, 64)) || (job->md5[0] && !is_hex(job->md5, 32))) {
        ota_update_report_rejected(job->job, "bad_request", "sha256/md5 khong dung dinh dang hex");
        return ESP_ERR_INVALID_ARG;
    }
    if (!ota_update_supported()) {
        ota_update_report_rejected(job->job, "no_partition", "thiet bi khong co phan vung OTA");
        return ESP_ERR_NOT_FOUND;
    }
    if (job->size && job->size > esp_ota_get_next_update_partition(NULL)->size) {
        ota_update_report_rejected(job->job, "size", "file lon hon phan vung OTA");
        return ESP_ERR_INVALID_SIZE;
    }
    s_job = *job;
    s_fail_code = NULL;
    s_state = OTA_STATE_RUNNING;     /* giữ chỗ, task sẽ begin lại */
    s_total = s_written = 0;
    set_msg("Dang tai file");
    if (s_job.job[0]) {
        ESP_LOGI(TAG, "Job %s: v%s, %u byte", s_job.job, s_job.version[0] ? s_job.version : "?",
                 (unsigned)s_job.size);
    }
    ESP_LOGI(TAG, "Tải firmware từ %.120s%s", s_job.url, strlen(s_job.url) > 120 ? "..." : "");
    if (xTaskCreate(url_task, "ota_url", 8192, NULL, 4, NULL) != pdPASS) {
        fail_code("no_memory", "khong tao duoc task tai", "Het bo nho");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ota_update_start_url(const char *url)
{
    static ota_job_t j;
    memset(&j, 0, sizeof(j));
    if (!url || strlen(url) >= sizeof(j.url)) return ESP_ERR_INVALID_ARG;
    strlcpy(j.url, url, sizeof(j.url));
    return ota_update_start_job(&j);
}