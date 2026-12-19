#include <Servo.h>
#include <util/atomic.h>

// ==========================================
// 1. 핀 설정
// ==========================================
const int trigPin1 = 11;
const int echoPin1 = 12;  // PB4 / PCINT4
const int motor1 = 5;

const int trigPin2 = 10;
const int echoPin2 = 9;   // PB1 / PCINT1
const int motor2 = 6;

// ==========================================
// 2. 서보 설정
// ==========================================
Servo servo1;
Servo servo2;

const int HOME_ANGLE = 90;
const int DOWN_ANGLE = 0;
const int ANGLE_STEP = 5;                    // [수정] 20 -> 5

const unsigned long MOTOR_INTERVAL = 15UL;   // [수정] 1 -> 15 (90도 이동에 약 270ms)
const unsigned long WAIT_TIME = 5000UL;
const unsigned long COOLDOWN_TIME = 5000UL;

int state1 = 0;
int state2 = 0;

int angle1 = HOME_ANGLE;
int angle2 = HOME_ANGLE;

unsigned long motorTimer = 0;
unsigned long timer1 = 0;
unsigned long timer2 = 0;

// 복귀 완료 후 쿨타임
unsigned long cooldownTimer = 0;
bool cooldownActive = false;

// [추가] PC(파이썬) 명령을 받으면 true → 아두이노 자체 판단 중지
bool pcControl = false;

// [v2] PC 명령이 이 시간 이상 끊기면 아두이노 자체 판단으로 복귀
const unsigned long PC_TIMEOUT = 3000UL;
unsigned long lastCmdTime = 0;

// ==========================================
// 3. ISR용 변수
// ==========================================
volatile uint8_t previousPinB = 0;

volatile unsigned long riseTime1 = 0;
volatile unsigned long riseTime2 = 0;

volatile unsigned long pulseWidth1 = 0;
volatile unsigned long pulseWidth2 = 0;

volatile bool echoReady1 = false;
volatile bool echoReady2 = false;

volatile bool timingEcho1 = false;
volatile bool timingEcho2 = false;

// ==========================================
// 4. 센서 데이터
// ==========================================
struct SensorData {
  float distance;
  float speed;
  float eta;

  float baselineDistance;
  unsigned long baselineTime;
  unsigned long lastValidTime;

  int triggerCount;
  bool active;

  unsigned long failedCount;

  // [추가] 중앙값 필터용 최근 측정값 3개
  float history[3];
  uint8_t historyIndex;
  uint8_t historyCount;
};

SensorData s1 = {
  -1, 0, 999,
  -1, 0, 0,
  0, false, 0,
  {0, 0, 0}, 0, 0
};

SensorData s2 = {
  -1, 0, 999,
  -1, 0, 0,
  0, false, 0,
  {0, 0, 0}, 0, 0
};

// ==========================================
// 5. 측정 설정
// ==========================================
const unsigned long SENSOR_INTERVAL = 40UL;  // [v2] 30 -> 40 (무반사 Echo 38ms보다 길게: 센서 간 간섭 방지)
const unsigned long SPEED_INTERVAL = 250UL;
const unsigned long SENSOR_TIMEOUT = 300UL;
const unsigned long ECHO_TIMEOUT = 25UL;

const float MIN_DISTANCE = 10.0; // [추가] 10cm 이상부터 감지
const float MAX_DISTANCE = 18.0; // 18cm 미만까지 감지
const float MIN_SPEED = 3.0;     // V 3 이상이면 감지
const float MAX_SPEED = 200.0;   // [수정] 400 -> 200 (실제 대상 속도에 맞춰 조정)
const float MAX_ETA = 2.0;

// "연속 측정 횟수" 기준 (센서당 약 80ms에 1회)
// [v2] 2 -> 4 : 속도는 250ms마다 갱신되므로 최소 한 번 이상 새 속도로 확인
const int REQUIRED_COUNT = 4;

unsigned long sensorTimer = 0;
unsigned long pingStart1 = 0;
unsigned long pingStart2 = 0;

bool pending1 = false;
bool pending2 = false;

int sensorTurn = 1;

// ==========================================
// 6. 핀 변경 인터럽트 ISR
// D12 = PB4, D9 = PB1
// ==========================================
ISR(PCINT0_vect) {
  uint8_t currentPinB = PINB;
  uint8_t changed = currentPinB ^ previousPinB;
  unsigned long t;

  // 센서 1: D12 / PB4
  if (changed & _BV(PB4)) {
    if (currentPinB & _BV(PB4)) {
      // Echo 상승 에지
      riseTime1 = micros();
      timingEcho1 = true;
    } else if (timingEcho1) {
      // Echo 하강 에지
      t = micros();
      pulseWidth1 = t - riseTime1;
      echoReady1 = true;
      timingEcho1 = false;
    }
  }

  // 센서 2: D9 / PB1
  if (changed & _BV(PB1)) {
    if (currentPinB & _BV(PB1)) {
      // Echo 상승 에지
      riseTime2 = micros();
      timingEcho2 = true;
    } else if (timingEcho2) {
      // Echo 하강 에지
      t = micros();
      pulseWidth2 = t - riseTime2;
      echoReady2 = true;
      timingEcho2 = false;
    }
  }

  previousPinB = currentPinB;
}

// 모터 1은 모터 2와 반대 방향으로 회전 (각도 반전)
void writeServo1(int angle) {
  servo1.write(180 - angle);
}

// ==========================================
// 7. 초음파 센서 트리거
// ==========================================
void triggerSensor(int trigPin) {
  digitalWrite(trigPin, LOW);
  delayMicroseconds(3);

  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);

  digitalWrite(trigPin, LOW);
}

// ==========================================
// 8. 거리 변환
// ==========================================
float convertDistance(unsigned long duration) {
  if (duration == 0) {
    return -1;
  }

  float d = duration * 0.0343f / 2.0f;

  if (d < 2.0f || d > 400.0f) {
    return -1;
  }

  return d;
}

// [추가] 3개 값의 중앙값
float median3(float a, float b, float c) {
  if (a > b) { float t = a; a = b; b = t; }
  if (b > c) { float t = b; b = c; c = t; }
  if (a > b) { float t = a; a = b; b = t; }
  return b;
}

// ==========================================
// 9. 센서 갱신
// ==========================================
void updateSensor(
    SensorData &s,
    float measured,
    unsigned long now
) {
  if (measured < 0) {
    s.failedCount++;

    if (s.lastValidTime == 0 ||
        now - s.lastValidTime > SENSOR_TIMEOUT) {
      s.distance = -1;
      s.speed = 0;
      s.eta = 999;
      s.triggerCount = 0;
      s.active = false;

      // [추가] 물체를 놓쳤으면 기준값과 필터 초기화
      s.baselineTime = 0;
      s.historyCount = 0;
      s.historyIndex = 0;
    }

    return;
  }

  s.lastValidTime = now;

  // [추가] 중앙값 필터: 한 번 튀는 값 제거
  s.history[s.historyIndex] = measured;
  s.historyIndex = (s.historyIndex + 1) % 3;

  if (s.historyCount < 3) {
    s.historyCount++;
  }

  if (s.historyCount < 3) {
    // 샘플 3개가 모일 때까지 대기
    return;
  }

  float filtered = median3(s.history[0], s.history[1], s.history[2]);

  s.distance = filtered;

  // 최초 측정값 등록
  if (s.baselineTime == 0) {
    s.baselineDistance = filtered;
    s.baselineTime = now;
    s.speed = 0;
    s.eta = 999;
    return;
  }

  unsigned long elapsed = now - s.baselineTime;

  if (elapsed >= SPEED_INTERVAL) {
    float dt = elapsed / 1000.0f;

    float rawSpeed =
        (s.baselineDistance - filtered) / dt;

    if (rawSpeed > 0 && rawSpeed <= MAX_SPEED) {
      // 접근 속도 부드럽게 반영
      s.speed = 0.6f * s.speed + 0.4f * rawSpeed;
    } else {
      // 멀어지거나 정지하면 속도 감소
      s.speed *= 0.35f;

      if (s.speed < MIN_SPEED) {
        s.speed = 0;
      }
    }

    s.baselineDistance = filtered;
    s.baselineTime = now;
  }

  // 도착 예상 시간
  if (s.speed >= MIN_SPEED) {
    s.eta = s.distance / s.speed;
  } else {
    s.eta = 999;
  }
}

// ==========================================
// 10. 접근 감지
// [수정] 새 측정 결과가 나올 때만 호출됨
// [수정] 거리(10cm 이상 20cm 미만) + 속도(V >= 3) 조건으로 감지
// ==========================================
void updateDetection(SensorData &s, unsigned long now) {
  bool approaching =
      s.distance >= MIN_DISTANCE &&
      s.distance < MAX_DISTANCE &&
      s.speed >= MIN_SPEED &&
      s.lastValidTime > 0 &&
      now - s.lastValidTime <= SENSOR_TIMEOUT;

  if (approaching) {
    if (s.triggerCount < REQUIRED_COUNT) {
      s.triggerCount++;
    }
  } else {
    s.triggerCount = 0;
  }

  s.active = s.triggerCount >= REQUIRED_COUNT;
}

// ==========================================
// 11. ISR 결과 처리
// ==========================================
void processEchoResults(unsigned long now) {
  unsigned long width1 = 0;
  unsigned long width2 = 0;

  bool ready1 = false;
  bool ready2 = false;

  // ISR에서 사용하는 데이터를 안전하게 복사
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
    if (echoReady1) {
      width1 = pulseWidth1;
      echoReady1 = false;
      ready1 = true;
    }

    if (echoReady2) {
      width2 = pulseWidth2;
      echoReady2 = false;
      ready2 = true;
    }
  }

  if (ready1 && pending1) {
    updateSensor(s1, convertDistance(width1), now);
    updateDetection(s1, now);
    pending1 = false;
  }

  if (ready2 && pending2) {
    updateSensor(s2, convertDistance(width2), now);
    updateDetection(s2, now);
    pending2 = false;
  }

  // 센서 1 응답 시간 초과
  if (pending1 && now - pingStart1 >= ECHO_TIMEOUT) {
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
      echoReady1 = false;
      timingEcho1 = false;
    }

    updateSensor(s1, -1, now);
    updateDetection(s1, now);
    pending1 = false;
  }

  // 센서 2 응답 시간 초과
  if (pending2 && now - pingStart2 >= ECHO_TIMEOUT) {
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
      echoReady2 = false;
      timingEcho2 = false;
    }

    updateSensor(s2, -1, now);
    updateDetection(s2, now);
    pending2 = false;
  }
}

// ==========================================
// 12. 모터 제어
// ==========================================
void updateMotors(unsigned long now) {
  if (now - motorTimer < MOTOR_INTERVAL) {
    return;
  }

  motorTimer = now;

  // ----------------------------------------
  // 모터 1 (모터 2와 반대 방향)
  // ----------------------------------------
  if (state1 == 1) {
    // 내려가는 중
    angle1 -= ANGLE_STEP;

    if (angle1 <= DOWN_ANGLE) {
      angle1 = DOWN_ANGLE;
      writeServo1(angle1);

      timer1 = now;
      state1 = 2;
    } else {
      writeServo1(angle1);
    }

  } else if (state1 == 2) {
    // 내려간 상태에서 5초 대기
    if (now - timer1 >= WAIT_TIME) {
      state1 = 3;
    }

  } else if (state1 == 3) {
    // 원래 위치로 복귀
    angle1 += ANGLE_STEP;

    if (angle1 >= HOME_ANGLE) {
      angle1 = HOME_ANGLE;
      writeServo1(angle1);

      state1 = 0;

      // 복귀 완료 시점부터 5초 쿨타임
      cooldownTimer = millis();
      cooldownActive = true;

      Serial.println("MOTOR 1 HOME - COOLDOWN START");
    } else {
      writeServo1(angle1);
    }
  }

  // ----------------------------------------
  // 모터 2
  // ----------------------------------------
  if (state2 == 1) {
    // 내려가는 중
    angle2 -= ANGLE_STEP;

    if (angle2 <= DOWN_ANGLE) {
      angle2 = DOWN_ANGLE;
      servo2.write(angle2);

      timer2 = now;
      state2 = 2;
    } else {
      servo2.write(angle2);
    }

  } else if (state2 == 2) {
    // 내려간 상태에서 5초 대기
    if (now - timer2 >= WAIT_TIME) {
      state2 = 3;
    }

  } else if (state2 == 3) {
    // 원래 위치로 복귀
    angle2 += ANGLE_STEP;

    if (angle2 >= HOME_ANGLE) {
      angle2 = HOME_ANGLE;
      servo2.write(angle2);

      state2 = 0;

      // 복귀 완료 시점부터 5초 쿨타임
      cooldownTimer = millis();
      cooldownActive = true;

      Serial.println("MOTOR 2 HOME - COOLDOWN START");
    } else {
      servo2.write(angle2);
    }
  }
}

// ==========================================
// 13. 모터 선택
// 두 센서 모두 감지(A=1)해야 작동
// S1의 V가 더 크면 모터 1, S2의 V가 더 크면 모터 2
// 쿨타임 중에는 작동 금지
// ==========================================
void chooseMotor() {
  // [추가] PC(파이썬) 제어 중이면 자체 판단 안 함
  if (pcControl) {
    return;
  }

  if (state1 != 0 || state2 != 0) {
    return;
  }

  unsigned long now = millis();

  if (cooldownActive) {
    if (now - cooldownTimer < COOLDOWN_TIME) {
      return;
    }

    cooldownActive = false;
    Serial.println("COOLDOWN FINISHED");
  }

  // 두 센서 모두 조건을 충족해야 작동
  if (!s1.active || !s2.active) {
    return;
  }

  if (s1.speed > s2.speed) {
    state1 = 1;
    Serial.println("MOTOR 1 START");
  } else if (s2.speed > s1.speed) {
    state2 = 1;
    Serial.println("MOTOR 2 START");
  }
}

// ==========================================
// [v2] PC 명령 수신
// 파이썬이 보내는 BLOCK_1 / BLOCK_2 / SAFE 처리
//  - BLOCK_1 : 1번 구역 차단 (모터 1 내림, 모터 2는 올림)
//  - BLOCK_2 : 2번 구역 차단 (모터 2 내림, 모터 1은 올림)
//  - SAFE    : 새 차단 없음 (내려간 차단기는 마지막 BLOCK 후 5초 뒤 복귀)
// 파이썬은 1초마다 같은 명령을 다시 보냄(하트비트)
//  → 위험이 계속되면 차단 시간이 계속 연장됨
//  → 명령이 3초 이상 끊기면 아두이노 자체 판단으로 복귀
// 처리 결과는 "ACK 명령" 으로 응답 → 파이썬은 ACK를 받은 뒤 음성 안내
// ==========================================
char cmdBuffer[16];
uint8_t cmdLength = 0;

void blockZone(int &myState, unsigned long &myTimer, int &otherState) {
  if (myState == 2) {
    myTimer = millis();      // 이미 내려가 있으면 5초 대기를 다시 시작(연장)
  } else if (myState == 0 || myState == 3) {
    myState = 1;             // 대기 중이거나 올라가는 중이면 다시 내림
  }
  // myState == 1(내려가는 중)이면 그대로 둠

  // 반대쪽 차단기가 내려가 있거나 내려가는 중이면 올림
  // (새 차단기를 먼저 내리면서 동시에 올리므로 두 구역이 동시에 열리지 않음)
  if (otherState == 1 || otherState == 2) {
    otherState = 3;
  }
}

void handleCommand(const char *cmd) {
  pcControl = true;   // 명령을 받으면 PC 제어 모드
  lastCmdTime = millis();

  if (strcmp(cmd, "BLOCK_1") == 0) {
    blockZone(state1, timer1, state2);
    Serial.println("ACK BLOCK_1");

  } else if (strcmp(cmd, "BLOCK_2") == 0) {
    blockZone(state2, timer2, state1);
    Serial.println("ACK BLOCK_2");

  } else if (strcmp(cmd, "SAFE") == 0) {
    Serial.println("ACK SAFE");

  } else {
    Serial.print("UNKNOWN CMD: ");
    Serial.println(cmd);
  }
}

void readSerialCommand() {
  while (Serial.available() > 0) {
    char c = Serial.read();

    if (c == '\r') {
      continue;
    }

    if (c == '\n') {
      if (cmdLength < sizeof(cmdBuffer)) {
        cmdBuffer[cmdLength] = '\0';
      }

      if (cmdLength > 0 && cmdLength < sizeof(cmdBuffer)) {
        handleCommand(cmdBuffer);
      }

      cmdLength = 0;

    } else if (cmdLength < sizeof(cmdBuffer) - 1) {
      cmdBuffer[cmdLength++] = c;

    } else {
      // 너무 긴 입력은 줄 끝까지 버림
      cmdLength = sizeof(cmdBuffer);
    }
  }
}

// ==========================================
// 14. 디버그 출력
// ==========================================
void printSensor(
    const char *name,
    SensorData &s,
    int state
) {
  Serial.print(name);
  Serial.print(" D=");
  Serial.print(s.distance, 1);

  Serial.print(" V=");
  Serial.print(s.speed, 1);

  Serial.print(" T=");

  if (s.eta > 100) {
    Serial.print("INF");
  } else {
    Serial.print(s.eta, 2);
  }

  Serial.print(" C=");
  Serial.print(s.triggerCount);

  Serial.print(" A=");
  Serial.print(s.active);

  Serial.print(" FAIL=");
  Serial.print(s.failedCount);

  Serial.print(" M=");
  Serial.print(state);

  Serial.print(" || ");
}

// ==========================================
// 15. 초기화
// ==========================================
void setup() {
  Serial.begin(115200);  // [수정] 9600 -> 115200

  pinMode(trigPin1, OUTPUT);
  pinMode(echoPin1, INPUT);

  pinMode(trigPin2, OUTPUT);
  pinMode(echoPin2, INPUT);

  digitalWrite(trigPin1, LOW);
  digitalWrite(trigPin2, LOW);

  servo1.attach(motor1);
  servo2.attach(motor2);

  writeServo1(HOME_ANGLE);
  servo2.write(HOME_ANGLE);

  // 현재 핀 상태 기록 후 PCINT 활성화
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
    previousPinB = PINB;

    // PCINT0 그룹 활성화
    PCICR |= _BV(PCIE0);

    // D9(PB1), D12(PB4) 변화 감지
    PCMSK0 |= _BV(PCINT1) | _BV(PCINT4);
  }

  delay(500);

  Serial.println("SMART BLIND CORNER READY - ISR");
}

// ==========================================
// 16. 메인 루프
// ==========================================
void loop() {
  unsigned long now = millis();

  // 모터 제어
  updateMotors(now);

  // ISR에서 수집한 Echo 결과 처리 (+ 감지 상태 갱신)
  processEchoResults(now);

  // 초음파 센서 번갈아 발사
  if (now - sensorTimer >= SENSOR_INTERVAL) {
    sensorTimer = now;

    if (sensorTurn == 1 && !pending1 && !pending2) {
      ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        echoReady1 = false;
        timingEcho1 = false;
      }

      triggerSensor(trigPin1);

      pingStart1 = millis();
      pending1 = true;
      sensorTurn = 2;

    } else if (sensorTurn == 2 && !pending1 && !pending2) {
      ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        echoReady2 = false;
        timingEcho2 = false;
      }

      triggerSensor(trigPin2);

      pingStart2 = millis();
      pending2 = true;
      sensorTurn = 1;
    }
  }

  now = millis();

  // [추가] PC 명령 수신
  readSerialCommand();

  // [v2] PC 명령이 끊기면 자체 판단 모드로 복귀
  if (pcControl && millis() - lastCmdTime > PC_TIMEOUT) {
    pcControl = false;
    Serial.println("PC TIMEOUT - AUTO MODE");
  }

  // 조건에 맞으면 모터 선택 (PC 제어 중이면 건너뜀)
  chooseMotor();

  // 디버그 출력
  static unsigned long printTimer = 0;

  if (now - printTimer >= 200) {   // [v2] 100 -> 200ms (시리얼 출력으로 루프가 막히는 시간 감소)
    printTimer = now;

    printSensor("S1", s1, state1);
    printSensor("S2", s2, state2);

    Serial.print("COOLDOWN=");
    Serial.print(cooldownActive);
    Serial.println();
  }
}