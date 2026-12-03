#pragma once
/*
 * cloud_protocol.h - Gói tin MQTT giữa Hộp cơm (ESP32-S3) và server (bản rút gọn, 1 thiết bị)
 * Mọi payload là JSON UTF-8. <root> = MQTT_TOPIC_ROOT (app_config.h), vd "hopcom-khkt2026".
 *
 *  Hướng   Topic             QoS Retain  Nội dung
 *  D -> S  <root>/status      1   có     {"state":"online","ip":"192.168.43.37","rssi":-58}
 *                                        {"state":"offline"}   <- Last Will (broker tự gửi khi mất kết nối)
 *  D -> S  <root>/telemetry   1   không  số đo + kết quả tự đánh giá, 10 s/lần và ngay khi mức đổi
 *  <root> mặc định "eft/{id}" -> eft/hc-xxxxxxxxxxxx/... ({id} = mã thiết bị)
 *  S -> D  <root>/cmd         1   không  lệnh điều khiển (không có phản hồi)
 *
 *  telemetry:
 *   {"food":"com","age_s":720,"budget_s":300,
 *    "t":28.5,"rh":67.1,"co2":830,"voc":29876,"nh3":0.912,"h2s":0.975,
 *    "level":"low","gas_level":"low","time_level":"ok","score":18,"msg":"Chua thay bat thuong",
 *    "thermal":"cooling","slope":-0.42}
 *   - food: "com" | "thit" | "ca" | "canh" | "trung"
 *   - age_s: tuổi phiên (s); budget_s: quỹ thời gian đã dùng (s, x2 khi > 32 °C), 3600 cảnh báo, 7200 hết
 *   - t (°C), rh (%), co2 (ppm) từ SCD40; voc = SRAW của SGP40 (VOC càng nhiều số càng NHỎ)
 *   - nh3 / h2s = Rs/R0 của MQ137 / MQ136 (khí càng nhiều số càng NHỎ)
 *   - Hệ thống bắt buộc đủ mọi trường: cảm biến nào chưa đo được (VD MQ đang làm nóng) thì KHÔNG gửi gói
 *   - thermal, slope chỉ gửi khi TELEMETRY_EXTRA_FIELDS = 1 (app_config.h)
 *   - level, gas_level: "invalid" | "low" | "check" | "strong";  time_level: "ok" | "warn" | "expired"
 *   - score: chỉ số khí S 0..100;  msg: ASCII không dấu (dòng thông báo trên OLED)
 *   - thermal: "hot" | "cooling" | "cooled" | "cold" | "unknown";  slope: °C/phút (3 phút gần nhất)
 *   - Thuật toán đánh giá (rule-0.1): food_eval.h / food_eval.c
 *
 *  cmd:
 *   {"cmd":"set_food","food":"thit"}      đổi món, giữ phiên + nền
 *   {"cmd":"new_session","food":"ca"}     phiên mới (food tuỳ chọn), lấy lại nền
 *   {"cmd":"set_interval","s":30}         chu kỳ telemetry 5..300 s
 *   {"cmd":"calibrate_mq"}                hiệu chuẩn MQ (không khí sạch)
 *   {"cmd":"reboot"}
 *   {"cmd":"ota","job":"<uuid>","version":"1.4.0","url":"https://...","size":1048576,
 *    "sha256":"<hex>","md5":"<hex>"}       cập nhật firmware (xem ota.h); job/version/size/sha256/md5 tuỳ chọn
 *
 *  ota (thiết bị gửi, <root>/ota, QoS 1, không retain): tiến trình job OTA, xem ota.h
 *  status online có thêm "fw": phiên bản firmware đang chạy
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "food_types.h"
#include "ota.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CLOUD_CMD_UNKNOWN = 0,
    CLOUD_CMD_NEW_SESSION,
    CLOUD_CMD_SET_FOOD,
    CLOUD_CMD_SET_INTERVAL,
    CLOUD_CMD_CALIBRATE_MQ,
    CLOUD_CMD_REBOOT,
    CLOUD_CMD_OTA,
} cloud_cmd_type_t;

typedef struct {
    cloud_cmd_type_t type;
    bool             has_food;
    food_group_t     food;
    uint32_t         interval_s;
} cloud_cmd_t;

#define CLOUD_TELEMETRY_REQUIRED (SENSOR_VALID_TEMP | SENSOR_VALID_HUM | SENSOR_VALID_CO2 | \
                                  SENSOR_VALID_VOC | SENSOR_VALID_NH3 | SENSOR_VALID_H2S)

/* Các hàm build_* trả về chuỗi JSON cấp phát động, caller phải free() */
char *cloud_protocol_build_status(const char *ip, int8_t rssi);
/* Trả NULL nếu thiếu số đo của cảm biến nào (xem CLOUD_TELEMETRY_REQUIRED) */
char *cloud_protocol_build_telemetry(const food_sensor_data_t *d, const food_session_t *s,
                                     const food_safety_t *r);

/* ESP_ERR_INVALID_RESPONSE: không phải JSON; ESP_ERR_INVALID_ARG: thiếu/sai tham số.
 * Lệnh ota: thông tin job ghi vào *job (job->job có id ngay cả khi lệnh sai, để báo lỗi). */
esp_err_t cloud_protocol_parse_cmd(const char *json, size_t len, cloud_cmd_t *out, ota_job_t *job);

bool food_group_from_code(const char *code, food_group_t *out);

#ifdef __cplusplus
}
#endif