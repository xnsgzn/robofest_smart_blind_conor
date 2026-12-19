import cv2
import serial
import serial.tools.list_ports
import threading
import time
import queue
import platform
import subprocess
import re
from ultralytics import YOLO

# ==================================================
# 0. 운영체제 판별
# ==================================================
OS_NAME = platform.system()          # "Windows" / "Darwin"(mac) / "Linux"
IS_WINDOWS = OS_NAME == "Windows"
IS_MAC = OS_NAME == "Darwin"

# mac은 OS 내장 say 명령을 사용하므로 pyttsx3가 필요 없음
pyttsx3 = None
if not IS_MAC:
    try:
        import pyttsx3
    except Exception as e:
        print("pyttsx3 불러오기 실패:", e)

# ==================================================
# 1. 설정
# ==================================================
TTS_RATE = 180
BLOCK_HOLD_SEC = 3.0    # BLOCK 상태 최소 유지 시간(초)
TTS_REPEAT_SEC = 6.0    # 같은 안내 문장 재생 최소 간격(초)
SERIAL_BAUD = 115200

# None이면 자동 탐색, 직접 지정하려면 "COM3" 또는 "/dev/cu.usbserial-1420"
SERIAL_PORT = None

CAMERA1_INDEX = 0
CAMERA2_INDEX = 1

# YOLO COCO 클래스: 배낭, 핸드백, 여행용 가방
LUGGAGE_CLASSES = [24, 26, 28]

# 아두이노/USB-시리얼 칩 식별 키워드
SERIAL_KEYWORDS = [
    "arduino", "ch340", "ch341", "ch910", "cp210", "ftdi",
    "usb serial", "usb-serial", "usbserial", "usbmodem",
    "wchusbserial",
]

# 운영체제별 한국어 음성 이름
KOREAN_VOICE_KEYWORDS = {
    "Windows": ["heami", "korean", "ko-kr"],
    "Darwin": ["yuna", "korean", "ko_kr"],
    "Linux": ["korean", "ko"],
}

# ==================================================
# 2. 전역 상태 변수
# ==================================================
heavy_load_cam1 = False
heavy_load_cam2 = False

camera_state_lock = threading.Lock()
tts_queue = queue.Queue()
tts_lock = threading.Lock()
stop_event = threading.Event()


# ==================================================
# 3. 운영체제별 장치 설정
# ==================================================
def find_serial_port():
    """연결된 아두이노 포트를 운영체제에 맞게 자동 탐색"""
    if SERIAL_PORT:
        return SERIAL_PORT

    ports = list(serial.tools.list_ports.comports())

    print("감지된 시리얼 포트:")
    for p in ports:
        print(f"  {p.device} | {p.description} | {p.manufacturer}")

    if IS_MAC:
        ports = [p for p in ports if p.device.startswith("/dev/cu.")]

    for p in ports:
        text = f"{p.device} {p.description} {p.manufacturer}".lower()
        if any(k in text for k in SERIAL_KEYWORDS):
            return p.device

    for p in ports:
        if IS_WINDOWS and p.device.upper().startswith("COM"):
            return p.device
        if IS_MAC and ("usb" in p.device.lower()):
            return p.device
        if OS_NAME == "Linux" and ("ttyUSB" in p.device or "ttyACM" in p.device):
            return p.device

    return None


def open_camera(index):
    """운영체제에 맞는 카메라 백엔드로 열기"""
    if IS_WINDOWS:
        backend = cv2.CAP_DSHOW
    elif IS_MAC:
        backend = cv2.CAP_AVFOUNDATION
    else:
        backend = cv2.CAP_V4L2

    cap = cv2.VideoCapture(index, backend)

    if not cap.isOpened():
        cap.release()
        cap = cv2.VideoCapture(index)

    return cap


def set_korean_voice(engine):
    """pyttsx3 엔진에서 한국어 음성 선택"""
    keywords = KOREAN_VOICE_KEYWORDS.get(OS_NAME, ["korean"])

    for v in engine.getProperty("voices"):
        langs = " ".join(
            l.decode("utf-8", "ignore") if isinstance(l, bytes) else str(l)
            for l in (getattr(v, "languages", None) or [])
        )
        text = f"{v.name} {v.id} {langs}".lower()

        if any(k in text for k in keywords):
            engine.setProperty("voice", v.id)
            print("TTS 음성:", v.name)
            return True

    print("한국어 음성을 찾지 못했습니다. 기본 음성을 사용합니다.")
    return False


def find_mac_korean_voice():
    """mac say 명령에서 사용할 한국어 음성 이름 찾기"""
    try:
        out = subprocess.run(
            ["say", "-v", "?"],
            capture_output=True, text=True, timeout=5
        ).stdout

        for line in out.splitlines():
            if "ko_KR" in line:
                name = line.split("ko_KR")[0].strip()
                print("TTS 음성:", name)
                return name

    except Exception as e:
        print("mac 음성 목록 확인 실패:", e)

    return None


# ==================================================
# 4. TTS 음성 안내
# ==================================================
def speak(text, urgent=False):
    if urgent:
        while True:
            try:
                tts_queue.get_nowait()
                tts_queue.task_done()
            except queue.Empty:
                break

    tts_queue.put(text)


def tts_worker_mac():
    voice = find_mac_korean_voice()

    while not stop_event.is_set():
        try:
            text = tts_queue.get(timeout=0.2)
        except queue.Empty:
            continue

        try:
            cmd = ["say", "-r", str(TTS_RATE)]
            if voice:
                cmd += ["-v", voice]
            cmd.append(text)

            with tts_lock:
                subprocess.run(cmd)

        except Exception as e:
            print("TTS 오류:", e)
        finally:
            tts_queue.task_done()


WIN_PS_SPEAK = (
    "Add-Type -AssemblyName System.Speech;"
    "$s = New-Object System.Speech.Synthesis.SpeechSynthesizer;"
    "$v = $s.GetInstalledVoices() | "
    "Where-Object { $_.VoiceInfo.Culture.Name -eq 'ko-KR' } | "
    "Select-Object -First 1;"
    "if ($v) { $s.SelectVoice($v.VoiceInfo.Name) };"
    "$s.Rate = 1;"
    "$s.Volume = 100;"
    "$s.Speak($env:TTS_TEXT)"
)


def tts_worker_windows_ps():
    import os
    print("TTS: PowerShell 음성으로 전환합니다.")

    while not stop_event.is_set():
        try:
            text = tts_queue.get(timeout=0.2)
        except queue.Empty:
            continue

        try:
            env = os.environ.copy()
            env["TTS_TEXT"] = text

            print("TTS 재생:", text)
            with tts_lock:
                r = subprocess.run(
                    ["powershell", "-NoProfile", "-Command", WIN_PS_SPEAK],
                    env=env,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="ignore",
                    creationflags=0x08000000,
                )
            if r.returncode != 0 or r.stderr.strip():
                print("TTS PowerShell 오류:", r.stderr.strip())

        except Exception as e:
            print("TTS 오류:", e)
        finally:
            tts_queue.task_done()


def tts_worker_pyttsx3():
    engine = None

    if pyttsx3 is None:
        if IS_WINDOWS:
            tts_worker_windows_ps()
        return

    try:
        engine = pyttsx3.init()
        engine.setProperty("rate", TTS_RATE)
        engine.setProperty("volume", 1.0)
        set_korean_voice(engine)

        while not stop_event.is_set():
            try:
                text = tts_queue.get(timeout=0.2)
            except queue.Empty:
                continue

            try:
                with tts_lock:
                    engine.say(text)
                    engine.runAndWait()
            except Exception as e:
                print("TTS 오류:", e)
            finally:
                tts_queue.task_done()

    except Exception as e:
        print("TTS 엔진 초기화 오류:", e)
        if IS_WINDOWS and not stop_event.is_set():
            tts_worker_windows_ps()
    finally:
        if engine is not None:
            try:
                engine.stop()
            except Exception:
                pass


def tts_worker():
    if IS_MAC:
        tts_worker_mac()
    else:
        tts_worker_pyttsx3()


# ==================================================
# 5. 아두이노 시리얼 통신
# ==================================================
SERIAL_PATTERN = re.compile(
    r"S1\s+D=([-\d.]+)\s+V=([-\d.]+)"
    r".*?"
    r"S2\s+D=([-\d.]+)\s+V=([-\d.]+)"
)

def parse_serial_line(line):
    m = SERIAL_PATTERN.search(line)
    if m:
        try:
            return tuple(float(x) for x in m.groups())
        except ValueError:
            return None

    data = line.split(",")
    if len(data) == 4:
        try:
            return tuple(float(x) for x in data)
        except ValueError:
            return None

    return None


def serial_worker():
    global heavy_load_cam1, heavy_load_cam2

    ser = None
    port = find_serial_port()

    if port is None:
        print("아두이노 포트를 찾지 못했습니다. USB 연결을 확인하세요.")
        return

    try:
        ser = serial.Serial(port, SERIAL_BAUD, timeout=1)
        time.sleep(2)
        print("아두이노 연결 완료:", port)

        ser.write(b"SAFE\n")
        ser.flush()

    except Exception as e:
        print("시리얼 연결 실패:", e)
        return

    current_state = "SAFE"
    state_changed_at = 0.0
    last_msg = None
    last_msg_at = 0.0

    try:
        while not stop_event.is_set():

            try:
                line = ser.readline().decode("utf-8", errors="ignore").strip()

                if not line:
                    continue

                parsed = parse_serial_line(line)

                if parsed is None:
                    print("[아두이노]", line)
                    continue

                distance1, speed1, distance2, speed2 = parsed

                with camera_state_lock:
                    cam1_heavy = heavy_load_cam1
                    cam2_heavy = heavy_load_cam2

                target_state = "SAFE"
                msg = None

                # ==================================================
                # 모터 동작 조건 
                # ==================================================
                # 조건 1: 10cm 이상 25cm 미만
                # 조건 2: 속도 3 이상
                cond1 = (10.0 <= distance1 < 18.0) and (speed1 >= 3.0)
                cond2 = (10.0 <= distance2 < 18.0) and (speed2 >= 3.0)

                # 두 구역 모두 조건을 만족했을 때 판단 시작
                if cond1 and cond2:
                    
                    # 1순위: AI 카메라 판단 (짐이 있는 보행자 보호)
                    if cam1_heavy and not cam2_heavy:
                        target_state = "BLOCK_2"
                        msg = "짐을 든 보행자가 있습니다. 2번 구역 보행자는 잠시 대기해주세요."

                    elif cam2_heavy and not cam1_heavy:
                        target_state = "BLOCK_1"
                        msg = "짐을 든 보행자가 있습니다. 1번 구역 보행자는 잠시 대기해주세요."

                    # 2순위: AI 조건이 동일할 경우 속도가 빠른 쪽 차단
                    elif speed1 > speed2:
                        target_state = "BLOCK_1"
                        msg = "교차로 혼잡 방지를 위해 1번 구역 보행자는 잠시 멈춰주세요."
                        
                    elif speed2 > speed1:
                        target_state = "BLOCK_2"
                        msg = "교차로 혼잡 방지를 위해 2번 구역 보행자는 잠시 멈춰주세요."

                now = time.time()

                if (
                    current_state != "SAFE"
                    and target_state != current_state
                    and now - state_changed_at < BLOCK_HOLD_SEC
                ):
                    continue

                if target_state != current_state:
                    try:
                        ser.write(f"{target_state}\n".encode("utf-8"))
                        ser.flush()

                        current_state = target_state
                        state_changed_at = now

                        if msg is not None and (
                            msg != last_msg
                            or now - last_msg_at >= TTS_REPEAT_SEC
                        ):
                            speak(msg, urgent=True)
                            last_msg = msg
                            last_msg_at = now

                        print("교차로 상태 변경:", current_state)

                    except Exception as e:
                        print("명령 전송 오류:", e)

            except Exception as e:
                print("시리얼 처리 오류:", e)
                time.sleep(0.1)

    finally:
        if ser is not None:
            try:
                if current_state != "SAFE":
                    ser.write(b"SAFE\n")
                    ser.flush()
                ser.close()
            except Exception:
                pass


# ==================================================
# 6. YOLO 객체 탐지
# ==================================================
def process_frame(frame, ai_model):
    results = ai_model(frame, verbose=False)

    people_boxes = []
    luggage_candidates = []
    is_heavy_load_detected = False

    for result in results:
        for box in result.boxes:
            cls_id = int(box.cls[0])
            xyxy = box.xyxy[0].cpu().numpy()

            if cls_id == 0:
                people_boxes.append(xyxy)
            elif cls_id in LUGGAGE_CLASSES:
                luggage_candidates.append(xyxy)

    for px1, py1, px2, py2 in people_boxes:
        luggage_count = 0

        for lx1, ly1, lx2, ly2 in luggage_candidates:
            cx = (lx1 + lx2) / 2
            cy = (ly1 + ly2) / 2

            margin = 50

            if (
                px1 - margin <= cx <= px2 + margin
                and py1 - margin <= cy <= py2 + margin
            ):
                luggage_count += 1
                cv2.rectangle(
                    frame,
                    (int(lx1), int(ly1)),
                    (int(lx2), int(ly2)),
                    (0, 165, 255),
                    2
                )

        if luggage_count >= 2:
            is_heavy_load_detected = True
            label = f"Person (Heavy: {luggage_count})"
            color = (0, 0, 255)
        else:
            label = f"Person (Load: {luggage_count})"
            color = (0, 255, 0)

        cv2.rectangle(
            frame,
            (int(px1), int(py1)),
            (int(px2), int(py2)),
            color,
            2
        )

        cv2.putText(
            frame,
            label,
            (int(px1), max(20, int(py1) - 10)),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.6,
            color,
            2
        )

    return frame, is_heavy_load_detected


# ==================================================
# 7. 메인 프로그램
# ==================================================
def main():
    global heavy_load_cam1, heavy_load_cam2

    print(f"운영체제: {OS_NAME} ({platform.release()})")
    print(f"파이썬: {platform.python_version()}")

    threading.Thread(target=tts_worker, daemon=True).start()
    threading.Thread(target=serial_worker, daemon=True).start()

    cap1 = open_camera(CAMERA1_INDEX)
    cap2 = open_camera(CAMERA2_INDEX)

    if not cap1.isOpened():
        print("1번 카메라를 열 수 없습니다.")
        cap1.release()
        cap2.release()
        stop_event.set()
        return

    if not cap2.isOpened():
        print("2번 카메라를 열 수 없습니다.")
        cap1.release()
        cap2.release()
        stop_event.set()
        return

    try:
        model = YOLO("yolov8n.pt")
        print("AI 카메라 분석을 시작합니다. 종료하려면 ESC 키를 누르세요.")

        while not stop_event.is_set():

            ret1, frame1 = cap1.read()
            ret2, frame2 = cap2.read()

            if not ret1 or not ret2:
                print("카메라 프레임을 읽지 못했습니다.")
                break

            frame2 = cv2.resize(
                frame2,
                (frame1.shape[1], frame1.shape[0])
            )

            frame1, cam1_heavy = process_frame(frame1, model)
            frame2, cam2_heavy = process_frame(frame2, model)

            with camera_state_lock:
                heavy_load_cam1 = cam1_heavy
                heavy_load_cam2 = cam2_heavy

            for frame, heavy in ((frame1, cam1_heavy), (frame2, cam2_heavy)):
                cv2.putText(
                    frame,
                    "Heavy load: " + ("YES" if heavy else "NO"),
                    (10, 30),
                    cv2.FONT_HERSHEY_SIMPLEX,
                    0.7,
                    (0, 0, 255) if heavy else (0, 255, 0),
                    2
                )

            combined = cv2.hconcat([frame1, frame2])
            cv2.imshow("Dual Camera AI & Ultrasonic", combined)

            if cv2.waitKey(1) & 0xFF == 27:
                break

    except Exception as e:
        print("메인 프로그램 오류:", e)
    finally:
        stop_event.set()
        cap1.release()
        cap2.release()
        cv2.destroyAllWindows()
        print("프로그램이 종료되었습니다.")

if __name__ == "__main__":
    main()