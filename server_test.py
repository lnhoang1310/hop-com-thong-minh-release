#!/usr/bin/env python3
"""
server_mau.py - Server mẫu cho Hộp cơm thông minh (1 thiết bị): nhận dữ liệu, ghi CSV, gửi lệnh

Cài đặt:   pip install paho-mqtt
Chạy:      python server_mau.py                         (mặc định broker.hivemq.com, root hopcom-khkt2026)
           python server_mau.py --broker 192.168.1.10   (broker riêng trong mạng LAN)
Gửi lệnh:  python server_mau.py --cmd set_food food=thit
           python server_mau.py --cmd new_session food=ca
           python server_mau.py --cmd set_interval s=30
           python server_mau.py --cmd calibrate_mq
Cập nhật firmware (OTA) từ GitHub Release mới nhất:
           python server_mau.py --ota
           python server_mau.py --ota https://.../hop_com_thong_minh.bin     (link khác)
--root phải GIỐNG MQTT_TOPIC_ROOT trong app_config.h.

Broker production Edu Food Track (mqtt.brotemplate.com:8883, TLS, topic eft/<deviceId>/...):
           python server_mau.py --prod --device hc-xxxxxxxxxxxx --user api --ota
  - --device: mã thiết bị, xem ở chân trang web cấu hình của hộp ("ID hc-...")
  - --user: tài khoản MQTT ĐƯỢC GHI vào eft/<deviceId>/cmd (tài khoản của chính thiết bị KHÔNG được ghi)
  - mật khẩu: --password, hoặc biến môi trường HOPCOM_MQTT_PASS, hoặc gõ khi được hỏi
  - lệnh gửi lên production tự hết hạn sau 60 s (thiết bị phải đang online)

Topic:  <root>/status    (thiết bị gửi, retain)  online / offline
        <root>/telemetry (thiết bị gửi)          số đo + kết quả thiết bị TỰ đánh giá
        <root>/cmd       (server gửi)            lệnh điều khiển
Thiết bị tự đo và tự đánh giá (food_eval.c); server chỉ nhận, in ra và ghi vào du_lieu_do.csv
để làm bảng thực nghiệm trong báo cáo.
"""

import argparse
import csv
import getpass
import json
import os
import ssl
import sys
import threading
import time
import uuid

import paho.mqtt.client as mqtt
from paho.mqtt.packettypes import PacketTypes
from paho.mqtt.properties import Properties

ROOT = "hopcom-khkt2026"  # đổi bằng --root; phải giống MQTT_TOPIC_ROOT của firmware
CSV_FILE = r"E:\KHKT\du_lieu_do.csv"  # đổi bằng --csv
OTA_URL = "https://github.com/lnhoang1310/hop-com-thong-minh-release/releases/latest/download/hop_com_thong_minh.bin"
PROD_BROKER, PROD_PORT, PROD_ROOT = "mqtt.brotemplate.com", 8883, "eft/{id}"
CMD_EXPIRY_S = 60
_connected = threading.Event()
_connect_rc = None
COLUMNS = [
    "food",
    "age_s",
    "budget_s",
    "t",
    "rh",
    "thermal",
    "slope",
    "co2",
    "voc",
    "nh3",
    "h2s",
    "score",
    "gas_level",
    "time_level",
    "level",
    "msg",
]


def log_csv(t):
    new = not os.path.exists(CSV_FILE)
    with open(CSV_FILE, "a", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        if new:
            w.writerow(["thoi_gian"] + COLUMNS)
        w.writerow([time.strftime("%Y-%m-%d %H:%M:%S")] + [t.get(k) for k in COLUMNS])


def on_connect(client, userdata, flags, reason_code, properties):
    global _connect_rc
    _connect_rc = reason_code
    print(f"[server] kết nối broker: {reason_code}")
    _connected.set()
    if reason_code.is_failure:
        return
    client.subscribe(f"{ROOT}/telemetry", qos=1)
    client.subscribe(f"{ROOT}/status", qos=1)


def on_message(client, userdata, msg):
    try:
        data = json.loads(msg.payload.decode("utf-8")) if msg.payload else {}
    except ValueError:
        print(f"[server] JSON lỗi trên {msg.topic}")
        return

    if msg.topic == f"{ROOT}/telemetry":
        log_csv(data)
        print(
            f"[server] {data.get('food')} T={data.get('t')}C ({data.get('thermal')}, {data.get('slope')} C/ph) "
            f"RH={data.get('rh')}% CO2={data.get('co2')} "
            f"VOC={data.get('voc')} NH3={data.get('nh3')} H2S={data.get('h2s')} | "
            f"S={data.get('score')} -> {data.get('level')} ({data.get('msg')})"
        )
    elif msg.topic == f"{ROOT}/status":
        print(f"[server] thiết bị: {data.get('state')} ip={data.get('ip', '-')}")


def make_client(broker, port, user, password, tls):
    c = mqtt.Client(
        mqtt.CallbackAPIVersion.VERSION2,
        client_id=f"hopcom-server-{uuid.uuid4().hex[:6]}",
        protocol=mqtt.MQTTv5,
    )
    if tls:
        c.tls_set(
            cert_reqs=ssl.CERT_REQUIRED
        )  # dùng kho CA của máy (có ISRG Root X1), kiểm tra tên máy chủ
    if user:
        c.username_pw_set(user, password)
    c.on_connect = on_connect
    c.on_message = on_message
    c.connect(broker, port, keepalive=30)
    return c


def send_cmd(c, cmd, kv):
    payload = {"cmd": cmd}
    for item in kv:
        k, _, v = item.partition("=")
        payload[k] = int(v) if v.isdigit() else v
    props = Properties(PacketTypes.PUBLISH)
    props.MessageExpiryInterval = (
        CMD_EXPIRY_S  # hệ thống quy định lệnh hết hạn sau 60 s
    )
    info = c.publish(f"{ROOT}/cmd", json.dumps(payload), qos=1, properties=props)
    try:
        info.wait_for_publish(10)
    except (RuntimeError, ValueError) as e:
        print(f"[server] gửi lệnh lỗi: {e}")
        return False
    if not info.is_published():
        print("[server] broker chưa xác nhận lệnh (hết 10 s)")
        return False
    print(f"[server] đã gửi lệnh lên {ROOT}/cmd: {payload}")
    return True


def main():
    global ROOT, CSV_FILE
    ap = argparse.ArgumentParser(description="Server mẫu Hộp cơm thông minh")
    ap.add_argument("--csv", default=CSV_FILE, help="file CSV ghi dữ liệu đo")
    ap.add_argument(
        "--prod",
        action="store_true",
        help=f"dùng broker production {PROD_BROKER}:{PROD_PORT} (TLS), topic gốc {PROD_ROOT}",
    )
    ap.add_argument("--broker", default=None, help="mặc định broker.hivemq.com")
    ap.add_argument(
        "--port",
        type=int,
        default=None,
        help="mặc định 1883 (8883 khi --prod hoặc --tls)",
    )
    ap.add_argument(
        "--tls", action="store_true", help="kết nối có TLS (tự bật khi cổng 8883)"
    )
    ap.add_argument(
        "--root",
        default=None,
        help="topic gốc, giống trên web cấu hình; {id} = --device",
    )
    ap.add_argument(
        "--device",
        default="",
        help="mã thiết bị hc-xxxxxxxxxxxx (thay cho {id} trong --root)",
    )
    ap.add_argument("--user", default="")
    ap.add_argument("--password", default=None)
    ap.add_argument(
        "--cmd",
        nargs="+",
        metavar="CMD",
        help="gửi lệnh rồi thoát, vd: --cmd set_food food=ca",
    )
    ap.add_argument(
        "--ota",
        nargs="?",
        const=OTA_URL,
        metavar="URL",
        help="gửi lệnh cập nhật firmware rồi thoát (bỏ URL = bản mới nhất trên GitHub Release)",
    )
    a = ap.parse_args()

    broker = a.broker or (PROD_BROKER if a.prod else "broker.hivemq.com")
    port = a.port or (PROD_PORT if (a.prod or a.tls) else 1883)
    tls = a.tls or a.prod or port == 8883
    root = a.root or (PROD_ROOT if a.prod else ROOT)
    if "{id}" in root:
        if not a.device:
            sys.exit(
                f"[server] topic gốc '{root}' cần mã thiết bị: thêm --device hc-xxxxxxxxxxxx"
            )
        root = root.replace("{id}", a.device)
    password = (
        a.password if a.password is not None else os.environ.get("HOPCOM_MQTT_PASS", "")
    )
    if a.user and not password:
        password = getpass.getpass(f"Mật khẩu MQTT của '{a.user}': ")
    if a.ota:
        a.cmd = ["ota", f"url={a.ota}"]

    ROOT = root
    CSV_FILE = a.csv
    if os.path.dirname(CSV_FILE):
        os.makedirs(os.path.dirname(CSV_FILE), exist_ok=True)
    print(
        f"[server] broker {broker}:{port}{' (TLS)' if tls else ''}, topic gốc '{ROOT}'"
    )

    try:
        c = make_client(broker, port, a.user, password, tls)
    except ssl.SSLError as e:
        sys.exit(f"[server] lỗi TLS: {e}")
    except OSError as e:
        sys.exit(f"[server] không kết nối được {broker}:{port}: {e}")
    if a.cmd:
        c.loop_start()
        if not _connected.wait(15):
            c.loop_stop()
            sys.exit("[server] hết 15 s mà broker chưa trả lời")
        if _connect_rc.is_failure:
            c.loop_stop()
            sys.exit(
                f"[server] broker từ chối: {_connect_rc} (sai user/mật khẩu, hoặc tài khoản không có quyền)"
            )
        ok = send_cmd(c, a.cmd[0], a.cmd[1:])
        if ok and a.cmd[0] == "ota":
            print(
                "[server] hộp sẽ tải firmware rồi tự khởi động lại (khoảng 1-2 phút). Theo dõi trạng thái:"
            )
            print("         chờ 'offline' rồi 'online'; Ctrl+C để thoát.")
            try:
                time.sleep(180)
            except KeyboardInterrupt:
                pass
        c.disconnect()
        c.loop_stop()
        sys.exit(0 if ok else 1)
    print(f"[server] đang chạy, ghi dữ liệu vào {CSV_FILE}. Ctrl+C để dừng.")
    c.loop_forever()


if __name__ == "__main__":
    main()
