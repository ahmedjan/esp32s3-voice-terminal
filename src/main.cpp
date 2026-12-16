#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h> // V7 版本
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SH110X.h>
#include <driver/i2s.h>
#include <vector>
// 本地私有配置（含密钥，已加入 .gitignore）；不存在时退回公开模板，保证 clone 后能直接编译
#if __has_include("config_local.h")
#include "config_local.h"
#else
#include "config_example.h"
#endif
#include "cn_font.h"

// ================= 硬件引脚定义 =================
#define BUTTON_PIN   0

// OLED I2C 引脚（按当前接线：SDA=9, SCL=8）
#define I2C_SDA      9
#define I2C_SCL      8

#define I2S_MIC_BCLK    42
#define I2S_MIC_DIN     41

#define I2S_SPK_BCLK    4
#define I2S_SPK_LRCLK   5
#define I2S_SPK_DOUT    17

// ================= 屏幕对象 =================
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
Adafruit_SH1106G display = Adafruit_SH1106G(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
bool screenOK = false;

// ================= UI 状态机 =================
enum UIState {
  UI_BOOT = 0,   // 启动
  UI_WIFI,       // 连 WiFi
  UI_CALIB,      // 校准底噪
  UI_TOKEN,      // 取 token
  UI_READY,      // 待说话（呼吸灯）
  UI_RECORD,     // 录音中（电平波形）
  UI_RECOGNIZE,  // 识别中（旋转弧）
  UI_THINK,      // 思考中（旋转弧）
  UI_SPEAK,      // 回答中（均衡器）
  UI_ERROR       // 没听清（闪烁感叹号）
};
static UIState  uiState    = UI_BOOT;
static String   uiLabel    = "BOOTING";
static String   uiDetail   = "";
static String   uiDetail2  = "";
static unsigned long uiLastDraw = 0;
static uint8_t  uiLevels[24] = {0};   // 录音电平滚动历史
static int      uiLevelIdx = 0;
volatile int    gLivePeak  = 0;       // 实时音量峰值，供屏幕动画任务读取
volatile unsigned long gSilenceMs = 0; // 当前连续静音时长，供屏幕显示"多久后开始处理"

// ================= 全局变量 =================
String baiduToken = "";
unsigned long tokenExpireTime = 0;

#define SAMPLE_RATE 16000
// 之前写死录 3 秒，长句直接被截断。现在检测到“说完”自动收尾，最长可录 33 秒
// （百度短语音识别单次上限 60 秒；33 秒 PCM 约 1.06MB，PSRAM 8MB 放得下）
#define MAX_RECORD_SECONDS 33
#define BUFFER_SIZE (MAX_RECORD_SECONDS * SAMPLE_RATE * 2)
#define REC_END_SILENCE_MS  3000  // 说完话后连续静音 3 秒才判定说完（用户要求：说完等 3 秒再开工；3 秒也能容纳句中停顿不截断）
#define REC_MIN_MS          700   // 至少要录这么久，才允许被静音判定收尾
#define REC_TAIL_MS         300   // 收尾时多保留一点尾音，避免吃掉最后一个字
// 判定一块"有声"：块内去直流后偏差超过阈值的采样点占比需达到该值。
// 用占比而非单点峰值，是为了抗偶发尖峰——否则说话结束后一个电脉冲就把静音计时清零，
// 导致永远收不了尾、一路录满 33 秒（表现为"说完话要干等二十几秒"）。
#define VOICED_RATIO_PCT    3     // 640 采样点里至少 3%(19个)超阈值才算有声
// 收尾用滑动窗口（而非"连续静音"）：环境里零星尖峰会打断连续计数，导致永远收不了尾。
// 统计最近 VAD_WIN_BLOCKS 块内的有声块数，占比<=VAD_QUIET_PCT 就认为说完了。
// 窗口与连续静音判据统一为 3 秒，避免句中停顿被切；两路判据取先到者，稳定 3 秒收尾。
#define VAD_WIN_BLOCKS      75    // 75 块 * 40ms = 3 秒窗口
#define VAD_QUIET_PCT       25    // 窗口内有声块占比 <=25% 视为安静（容许环境噪声，确保 3 秒左右稳定收尾）
uint8_t *recordBuffer = nullptr;

// VAD 状态
int voiceThreshold = 600;   // 触发阈值（相对直流均值的峰值偏差）
int noisePeak = 0;          // 开机校准得到的环境噪声峰值
unsigned long lastInteractionEnd = 0;
unsigned long wakeCooldownUntil = 0;   // 唤醒检测被噪声拒绝后的短冷却，防止反复触发

// ================= 会话状态机（唤醒词 + 可打断） =================
// IDLE: 待唤醒，只听"哈喽"；AWAKE: 已唤醒，听用户指令；BUSY: 正在录音/识别/播放
enum SessionState { SESS_IDLE = 0, SESS_AWAKE, SESS_BUSY };
volatile SessionState sessState = SESS_IDLE;
unsigned long awakeUntil = 0;          // 唤醒后多久没说话就退回待唤醒
#define AWAKE_TIMEOUT_MS  10000        // 唤醒后等待指令的超时（10 秒）
// 唤醒词：命中任意一个即唤醒。百度常把"哈喽"识别成这些形式，故全部收录。
// 短词识别易错，匹配用"包含子串"，宽松一点宁可多唤醒。
static const char *WAKE_WORDS[] = {"哈喽", "哈罗", "哈喽哈喽", "hello", "嗨喽", "好喽", "哈喽喽"};
#define WAKE_WORD_COUNT  (sizeof(WAKE_WORDS) / sizeof(WAKE_WORDS[0]))
// 打断：播放期间在分段间隙检测用户开口，命中则停止后续播放并转入录音
volatile bool gBargeIn = false;        // 播放分段间隙检测到用户想说话后置 true
volatile bool gSessionActive = false;  // 有交互在进行，避免 UI/中断误改状态
bool gCanBargeIn = false;              // 仅在播放 AI 回复时允许打断（唤醒问候语不可打断）
// 打断时在间隙里已经录到的用户语音（存在 recordBuffer 里），要接着当新指令处理，不能丢
volatile bool gBargeAudioReady = false;
volatile size_t gBargeBytes = 0;

// ================= 函数原型 =================
void initScreen();
void uiSetState(UIState st, const String &label, const String &detail = "", const String &detail2 = "");
void uiTick(int livePeak = -1);
void uiTask(void *param);
void screenShow(const String &line1, const String &line2 = "", const String &line3 = "");
void initMic();
void initSpeaker();
void calibrateNoiseFloor();
void handleVoiceInteraction(const int16_t *firstChunk, size_t firstBytes);
bool containsWakeWord(const String &text);
void handleWakeWord(const int16_t *firstChunk, size_t firstBytes);
void enterAwake();
void getBaiduToken();
String callBaiduASR(const int16_t *audioData, size_t audioLen, int devPid);
void appendBase64To(char *out, const uint8_t *data, size_t length);
String callLLM(String userText);
String base64Encode(const uint8_t *data, size_t length);
void appendBase64(String &out, const uint8_t *data, size_t length);
String decodeChunkedBody(const String &raw);
String urlEncode(const String &s);
bool speakTextBaidu(const String &text);

void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println("\n=== ESP32-S3 Audio System Init ===");

  // 屏幕要最先初始化，后续步骤都能显示进度
  initScreen();
  uiSetState(UI_BOOT, "系统启动", "ESP32-S3 助手");

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  uiSetState(UI_WIFI, "连接 WiFi", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi Connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());

  initMic();
  initSpeaker();

  // 10 秒录音缓冲 = 320KB，放 PSRAM（N16R8 有 8MB PSRAM），不够再退回内部 RAM
  recordBuffer = psramFound() ? (uint8_t*)ps_malloc(BUFFER_SIZE) : nullptr;
  if (!recordBuffer) recordBuffer = (uint8_t*)malloc(BUFFER_SIZE);
  if (!recordBuffer) {
    Serial.println("[ERROR] Failed to allocate record buffer!");
    uiSetState(UI_ERROR, "出错", "内存分配失败");
    while (1) delay(1000);
  }
  Serial.printf("[OK] Record buffer %d bytes (psram=%d)\n", (int)BUFFER_SIZE, psramFound());
  
  uiSetState(UI_CALIB, "校准环境音", "请保持安静");
  calibrateNoiseFloor();

  uiSetState(UI_TOKEN, "获取令牌", "百度语音");
  getBaiduToken();

  uiSetState(UI_READY, "待唤醒", "请说 哈喽 唤醒");
  Serial.println("\n=== System Ready ===");
  Serial.printf("[READY] Always listening, threshold=%d | psram=%d (%d KB)\n",
                voiceThreshold, (int)psramFound(), (int)(ESP.getPsramSize() / 1024));

  // 独立任务驱动屏幕动画：录音/网络请求会阻塞 loop，用单独任务保证动画始终流畅
  xTaskCreate(uiTask, "uiTask", 4096, NULL, 1, NULL);
}

// ================= 自动语音检测（VAD）参数 =================
// 每块 40ms：16000 * 0.04 = 640 采样点
#define VAD_CHUNK_SAMPLES 640
#define VAD_CHUNK_BYTES   (VAD_CHUNK_SAMPLES * 2)

// 计算一块采样的峰值偏差（去掉直流分量，麦克风有 ~400 的直流偏置）
static int chunkPeakDev(const int16_t *s, size_t count) {
  if (count == 0) return 0;
  long sum = 0;
  for (size_t i = 0; i < count; i++) sum += s[i];
  int mean = (int)(sum / (long)count);
  int peak = 0;
  for (size_t i = 0; i < count; i++) {
    int d = abs((int)s[i] - mean);
    if (d > peak) peak = d;
  }
  return peak;
}

// 统计一块内去直流后偏差超过阈值的采样点数量。
// 说话时大量采样点超阈值；偶发尖峰只有零星几个点超阈值。用数量判定能有效区分二者。
static int chunkVoicedCount(const int16_t *s, size_t count, int thr) {
  if (count == 0) return 0;
  long sum = 0;
  for (size_t i = 0; i < count; i++) sum += s[i];
  int mean = (int)(sum / (long)count);
  int voiced = 0;
  for (size_t i = 0; i < count; i++) {
    if (abs((int)s[i] - mean) > thr) voiced++;
  }
  return voiced;
}

// 开机校准环境噪声：静默 1.6 秒，取块峰值的 75 分位数作底噪
// （不能用最大值：上电瞬间麦克风有一下很大的冲击，会把阈值顶到无法触发）
void calibrateNoiseFloor() {
  const int N = 40;              // 40 * 40ms = 1.6s
  int16_t buf[VAD_CHUNK_SAMPLES];
  int peaks[N];
  size_t n = 0;

  // 先丢掉前 400ms，等麦克风稳定
  unsigned long flushEnd = millis() + 400;
  while (millis() < flushEnd) {
    i2s_read(I2S_NUM_0, buf, sizeof(buf), &n, portMAX_DELAY);
  }

  for (int i = 0; i < N; i++) {
    i2s_read(I2S_NUM_0, buf, sizeof(buf), &n, portMAX_DELAY);
    peaks[i] = (n >= VAD_CHUNK_BYTES) ? chunkPeakDev(buf, n / 2) : 0;
  }

  // 插入排序后取 75 分位
  for (int i = 1; i < N; i++) {
    int key = peaks[i], j = i - 1;
    while (j >= 0 && peaks[j] > key) { peaks[j + 1] = peaks[j]; j--; }
    peaks[j + 1] = key;
  }
  noisePeak = peaks[(N * 3) / 4];
  voiceThreshold = noisePeak * 4;
  if (voiceThreshold < 800) voiceThreshold = 800;
  if (voiceThreshold > 8000) voiceThreshold = 8000;
  Serial.printf("[VAD] noisePeak(p75)=%d, trigger threshold=%d\n", noisePeak, voiceThreshold);
}

// 判断识别文本里是否含唤醒词（宽松子串匹配，容错"哈喽/哈罗/hello"等百度常见识别结果）
bool containsWakeWord(const String &text) {
  String t = text;
  t.toLowerCase();                       // hello 等英文统一小写
  for (size_t i = 0; i < WAKE_WORD_COUNT; i++) {
    String w = String(WAKE_WORDS[i]);
    w.toLowerCase();
    if (t.indexOf(w) >= 0) return true;
  }
  return false;
}

// 进入唤醒态：播报提示语，开启指令超时窗口
void enterAwake() {
  sessState = SESS_AWAKE;
  awakeUntil = millis() + AWAKE_TIMEOUT_MS;
  uiSetState(UI_SPEAK, "已唤醒", "我在呢，请讲");
  Serial.println("[WAKE] matched! -> AWAKE, playing greeting");
  speakTextBaidu("我在呢，有什么可以帮您");   // 固定提示语，走百度 TTS
  lastInteractionEnd = millis();              // 避免提示语尾音立刻触发下一轮
  awakeUntil = millis() + AWAKE_TIMEOUT_MS;   // 播报后重新计时
  uiSetState(UI_READY, "正在聆听", "请说话");
}

// 待唤醒处理：短录一段 → 百度 ASR → 判断是否唤醒词。
// 只录约 1.2 秒（唤醒词很短），避免长录音拖慢唤醒响应。
// firstChunk/firstBytes 是 loop() 里触发唤醒的那一块（可能含"哈"的起音），纳入录音。
void handleWakeWord(const int16_t *firstChunk, size_t firstBytes) {
  if (baiduToken.length() == 0) return;
  gSessionActive = true;

  const size_t samplesPerMs = SAMPLE_RATE / 1000;
  memcpy(recordBuffer, firstChunk, firstBytes);
  size_t total = firstBytes;
  int voicedBlocks = 1;
  static int16_t stage[VAD_CHUNK_SAMPLES];

  // 起音校验：先看前 200ms（5 块）至少 4 块有声才算真说话。
  // 房间底噪峰值常年很高，单块尖峰很容易超过阈值；这道门把噪声/咔哒快速挡掉，
  // 避免每次噪声都白录 1.2 秒 + 发一次百度 ASR（省流量、也避免拖慢主循环）。
  int onsetVoiced = 1, onsetChunks = 1;
  while (onsetChunks < 5 && total < BUFFER_SIZE) {
    size_t n = 0;
    i2s_read(I2S_NUM_0, stage, VAD_CHUNK_BYTES, &n, portMAX_DELAY);
    if (n == 0) break;
    memcpy(recordBuffer + total, stage, n);
    int vc = chunkVoicedCount(stage, n / 2, voiceThreshold);
    if ((long)vc * 100 >= (long)(n / 2) * VOICED_RATIO_PCT) { voicedBlocks++; onsetVoiced++; }
    total += n;
    onsetChunks++;
  }
  if (onsetVoiced < 4) {
    Serial.printf("[WAKE] noise rejected (onset %d/5)\n", onsetVoiced);
    gSessionActive = false;
    // 噪声/短脉冲：保持当前 Sleeping 界面不动，不要切到"Wake?"再切回来（否则屏幕来回闪）
    wakeCooldownUntil = millis() + 500;   // 短冷却，避免噪声每 200ms 就触发一次检测
    return;
  }

  // 起音校验通过，确认像真说话，这时才切到"识别中"界面
  uiSetState(UI_RECOGNIZE, "识别唤醒词", "正在听");

  const size_t WAKE_MS = 1200;            // 唤醒词短录时长
  unsigned long deadlineMs = millis() + WAKE_MS + 400;
  while (total < BUFFER_SIZE && millis() < deadlineMs) {
    size_t n = 0;
    i2s_read(I2S_NUM_0, stage, VAD_CHUNK_BYTES, &n, portMAX_DELAY);
    if (n == 0) break;
    memcpy(recordBuffer + total, stage, n);
    int vc = chunkVoicedCount(stage, n / 2, voiceThreshold);
    if ((long)vc * 100 >= (long)(n / 2) * VOICED_RATIO_PCT) voicedBlocks++;
    total += n;
  }
  total &= ~(size_t)1;

  String wakeText = callBaiduASR((const int16_t *)recordBuffer, total, 1537);
  Serial.printf("[WAKE] ASR='%s'\n", wakeText.c_str());
  gSessionActive = false;

  if (containsWakeWord(wakeText)) {
    enterAwake();
  } else {
    uiSetState(UI_READY, "待唤醒", "请说 哈喽 唤醒");
  }
}

void loop() {
  static int16_t chunk[VAD_CHUNK_SAMPLES];
  static unsigned long lastLog = 0;

  // 播放中被用户打断：立刻用刚捕获的语音继续录音→识别→回答，不等下一次按键/唤醒
  if (gBargeAudioReady) {
    handleVoiceInteraction(nullptr, 0);
    return;
  }

  size_t n = 0;
  esp_err_t err = i2s_read(I2S_NUM_0, chunk, sizeof(chunk), &n, portMAX_DELAY);
  if (err != ESP_OK || n < VAD_CHUNK_BYTES) return;

  int peak = chunkPeakDev(chunk, n / 2);

  // 每秒打印一次底噪，便于调阈值
  if (millis() - lastLog > 1000) {
    lastLog = millis();
    Serial.printf("[VAD] peak=%d (thr=%d)\n", peak, voiceThreshold);
  }

  // 更新实时音量给屏幕动画任务读取（录音阻塞 loop 时由录音循环自己更新）
  gLivePeak = peak;

  // 交互刚结束的 1.5 秒内不触发，避免回声/尾音连发
  if (millis() - lastInteractionEnd < 1500) return;

  // 已唤醒但超时没说指令 → 退回待唤醒
  if (sessState == SESS_AWAKE && millis() > awakeUntil) {
    sessState = SESS_IDLE;
    uiSetState(UI_READY, "待唤醒", "请说 哈喽 唤醒");
    Serial.println("[WAKE] timeout, back to idle");
  }

  if (peak <= voiceThreshold) return;

  if (sessState == SESS_IDLE) {
    // 待唤醒：短录一段，识别是不是唤醒词"哈喽"
    if (millis() < wakeCooldownUntil) return;
    handleWakeWord(chunk, n);
  } else if (sessState == SESS_AWAKE) {
    // 已唤醒：正常处理用户指令
    handleVoiceInteraction(chunk, n);
  }
  // SESS_BUSY：交互进行中，loop 一般被阻塞，这里不响应新声音
}

void initMic() {
  i2s_config_t i2sConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 64,
    .use_apll = true,
  };

  // PDM RX 模式：时钟走 WS 引脚（不是 BCK），数据走 DIN
  i2s_pin_config_t pinConfig = {
    .bck_io_num = I2S_PIN_NO_CHANGE,
    .ws_io_num = I2S_MIC_BCLK,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_MIC_DIN
  };

  esp_err_t err = i2s_driver_install(I2S_NUM_0, &i2sConfig, 0, NULL);
  if (err != ESP_OK) {
    Serial.printf("[ERROR] Mic driver install failed: %d\n", err);
    while (1) delay(1000);
  }
  
  i2s_set_pin(I2S_NUM_0, &pinConfig);
  Serial.println("[OK] Mic initialized");
}

// 功放静音停放：开机不装 I2S 驱动，把三条信号线拉低。
// NS4168 模块没有引出 CTRL 脚，功放一直处于使能状态；
// 如果 BCLK/LRCLK/SDATA 悬空或被 I2S1 空转驱动，喇叭就会“噶叫”/啸叫。
// 等真正要播放 TTS 时再调 speakerStart() 安装 TX 驱动。
void initSpeaker() {
  pinMode(I2S_SPK_BCLK, OUTPUT);
  pinMode(I2S_SPK_LRCLK, OUTPUT);
  pinMode(I2S_SPK_DOUT, OUTPUT);
  digitalWrite(I2S_SPK_BCLK, LOW);
  digitalWrite(I2S_SPK_LRCLK, LOW);
  digitalWrite(I2S_SPK_DOUT, LOW);
  Serial.println("[OK] Speaker parked (silent)");
}

// 需要播放时再调用：安装 I2S1 TX 驱动。
// 实测（纯音自检）：ONLY_LEFT + PLL 时钟（不用 APLL）出声干净；
// ONLY_RIGHT 模式在 legacy 驱动下数据排布异常，听感是电流杂音，不能用。
void speakerStart() {
  i2s_config_t i2sConfig = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false,
  };

  i2s_pin_config_t pinConfig = {
    .bck_io_num = I2S_SPK_BCLK,
    .ws_io_num = I2S_SPK_LRCLK,
    .data_out_num = I2S_SPK_DOUT,
    .data_in_num = I2S_PIN_NO_CHANGE
  };

  esp_err_t err = i2s_driver_install(I2S_NUM_1, &i2sConfig, 0, NULL);
  if (err != ESP_OK) {
    Serial.printf("[ERROR] Speaker driver install failed: %d\n", err);
    return;
  }
  i2s_set_pin(I2S_NUM_1, &pinConfig);
  i2s_zero_dma_buffer(I2S_NUM_1);
  Serial.println("[OK] Speaker started");
}

// 播放结束：卸载驱动并把三条线拉回低电平，避免残留噪声
void speakerStop() {
  i2s_driver_uninstall(I2S_NUM_1);
  pinMode(I2S_SPK_BCLK, OUTPUT);
  pinMode(I2S_SPK_LRCLK, OUTPUT);
  pinMode(I2S_SPK_DOUT, OUTPUT);
  digitalWrite(I2S_SPK_BCLK, LOW);
  digitalWrite(I2S_SPK_LRCLK, LOW);
  digitalWrite(I2S_SPK_DOUT, LOW);
}

void handleVoiceInteraction(const int16_t *firstChunk, size_t firstBytes) {
  Serial.println("\n--- [Voice Detected] ---");
  unsigned long tStart = millis();   // 计时：从检测到人声开始，定位端到端延迟
  sessState = SESS_BUSY;
  gBargeIn = false;

  // 触发块放进缓冲，然后边录边判停：说完停顿 REC_END_SILENCE_MS 就收尾，最长 33 秒
  bool fromBarge = gBargeAudioReady;   // 来自播放中打断：recordBuffer 里已有捕获的开头
  gBargeAudioReady = false;
  size_t total;
  int voicedChunks;
  int recPeak;
  const size_t samplesPerMs = SAMPLE_RATE / 1000;   // 16 samples/ms

  if (fromBarge) {
    total = gBargeBytes;
    if (total > BUFFER_SIZE) total = BUFFER_SIZE;
    total &= ~(size_t)1;
    voicedChunks = 4;                  // 打断时已确认有人声，跳过"太短"丢弃
    recPeak = chunkPeakDev((const int16_t *)recordBuffer, total / 2);
    Serial.printf("[BARGE-IN] continue with %d ms captured speech\n",
                  (int)(total / 2 / samplesPerMs));
  } else {
    memcpy(recordBuffer, firstChunk, firstBytes);
    total = firstBytes;
    voicedChunks = 1;
    recPeak = chunkPeakDev(firstChunk, firstBytes / 2);
  }
  unsigned long silenceMs = 0;
  size_t lastVoicedEnd = total;

  // 滑动窗口收尾：环形记录最近 VAD_WIN_BLOCKS 块是否"有声"，容许零星噪声穿插
  uint8_t voicedWin[VAD_WIN_BLOCKS] = {0};
  int winIdx = 0;
  int winVoicedCount = 0;   // 窗口内有声块数量
  int blocksSeen = 0;       // 已处理的块数（窗口未填满前不判收尾）

  // 起音校验：前 200ms（5 块）里至少 160ms（4 块）有声才算真说话。
  // 环境里 80ms 左右的短促脉冲（咔哒/电脉冲）会在这里被快速丢弃，
  // 不会占着录音不放、也不会打断后面真正说的话。
  if (!fromBarge) {
  int onsetVoiced = 1;
  int onsetChunks = 1;
  while (onsetChunks < 5 && total < BUFFER_SIZE) {
    size_t want = BUFFER_SIZE - total;
    if (want > VAD_CHUNK_BYTES) want = VAD_CHUNK_BYTES;
    static int16_t stage[VAD_CHUNK_SAMPLES];
    size_t n = 0;
    i2s_read(I2S_NUM_0, stage, want, &n, portMAX_DELAY);
    if (n == 0) break;
    memcpy(recordBuffer + total, stage, n);
    int p = chunkPeakDev(stage, n / 2);
    int vc = chunkVoicedCount(stage, n / 2, voiceThreshold);
    bool voiced = ((long)vc * 100 >= (long)(n / 2) * VOICED_RATIO_PCT);
    if (voiced) {
      voicedChunks++;
      onsetVoiced++;
      silenceMs = 0;
      lastVoicedEnd = total + n;
    } else {
      silenceMs += (unsigned long)(n / 2 / samplesPerMs);
    }
    winVoicedCount -= voicedWin[winIdx];
    voicedWin[winIdx] = voiced ? 1 : 0;
    winVoicedCount += voiced ? 1 : 0;
    winIdx = (winIdx + 1) % VAD_WIN_BLOCKS;
    if (blocksSeen < VAD_WIN_BLOCKS) blocksSeen++;
    if (p > recPeak) recPeak = p;
    total += n;
    onsetChunks++;
  }
  if (onsetVoiced < 4) {
    Serial.printf("[VAD] short pulse rejected (onset voiced=%d/5)\n", onsetVoiced);
    sessState = SESS_AWAKE;                    // 仍在唤醒态，继续等用户说话
    awakeUntil = millis() + AWAKE_TIMEOUT_MS;
    uiSetState(UI_READY, "正在聆听", "请说话");
    return;
  }
  }

  gSilenceMs = 0;
  uiSetState(UI_RECORD, "正在录音", "请说话");

  while (total < BUFFER_SIZE) {
    size_t want = BUFFER_SIZE - total;
    if (want > VAD_CHUNK_BYTES) want = VAD_CHUNK_BYTES;
    // i2s_read 先读到内部 RAM 的小缓冲，再拷进 PSRAM 大缓冲：
    // 避免 I2S RX DMA 直接落到 PSRAM 上（S3 的 DMA 对 PSRAM 支持有坑）
    static int16_t stage[VAD_CHUNK_SAMPLES];
    size_t n = 0;
    i2s_read(I2S_NUM_0, stage, want, &n, portMAX_DELAY);
    if (n == 0) break;
    memcpy(recordBuffer + total, stage, n);
    unsigned long durMs = (unsigned long)(n / 2 / samplesPerMs);
    int p = 0;
    if (n >= VAD_CHUNK_BYTES) {
      p = chunkPeakDev(stage, n / 2);
      // 用"超阈值采样点占比"判定是否还在说话，抗偶发尖峰：
      // 单个噪声尖峰(p 很高但只有几个点超阈值)不再把 silenceMs 清零，
      // 否则静音计时永远累积不到 1 秒，录音一路撞到 33 秒上限。
      int vc = chunkVoicedCount(stage, n / 2, voiceThreshold);
      bool voiced = ((long)vc * 100 >= (long)(n / 2) * VOICED_RATIO_PCT);
      if (voiced) {
        voicedChunks++;
        silenceMs = 0;
        lastVoicedEnd = total + n;
      } else {
        silenceMs += durMs;
      }
      if (p > recPeak) recPeak = p;
      gLivePeak = p;
      // 更新滑动窗口
      winVoicedCount -= voicedWin[winIdx];
      voicedWin[winIdx] = voiced ? 1 : 0;
      winVoicedCount += voiced ? 1 : 0;
      winIdx = (winIdx + 1) % VAD_WIN_BLOCKS;
      if (blocksSeen < VAD_WIN_BLOCKS) blocksSeen++;
    } else {
      silenceMs += durMs;
    }
    unsigned long totalMs = (unsigned long)(total / 2 / samplesPerMs);
    // 收尾判据（二选一，取更快的）：
    //  1) 连续静音满 3 秒（无噪声干扰时的快速路径）
    //  2) 3 秒滑动窗口内有声块占比 <= 25%（容许环境零星尖峰穿插，避免一路录满 33 秒）
    bool quietByWindow = (blocksSeen >= VAD_WIN_BLOCKS) &&
                         (winVoicedCount * 100 <= VAD_WIN_BLOCKS * VAD_QUIET_PCT);
    // 屏幕倒计时进度取两条路径中更靠前的：连续静音时长，或窗口安静程度折算的等价静音时长。
    // 这样即使零星尖峰打断连续静音，倒计时也会随窗口安静度推进，显示与实际收尾一致。
    unsigned long windowQuietMs = 0;
    if (blocksSeen >= VAD_WIN_BLOCKS) {
      int quietBlocks = VAD_WIN_BLOCKS - winVoicedCount;
      windowQuietMs = (unsigned long)quietBlocks * 40;   // 每块 40ms
    }
    gSilenceMs = max(silenceMs, windowQuietMs);
    total += n;

    if (totalMs >= REC_MIN_MS && (silenceMs >= REC_END_SILENCE_MS || quietByWindow)) break;
  }

  bool hitCap = (total >= BUFFER_SIZE);

  // 砍掉尾部多余静音，只保留 REC_TAIL_MS 的尾音
  size_t tailBytes = (size_t)REC_TAIL_MS * samplesPerMs * 2;
  size_t keep = lastVoicedEnd + tailBytes;
  if (keep < total) total = keep;
  total &= ~(size_t)1;
  size_t bytesRead = total;
  unsigned long recMs = (unsigned long)(bytesRead / 2 / samplesPerMs);

  Serial.printf("[DEBUG] Recorded %d bytes (%lu ms), peak=%d, voicedChunks=%d, winVoiced=%d/%d%s\n",
                (int)bytesRead, recMs, recPeak, voicedChunks, winVoicedCount, blocksSeen,
                hitCap ? " [hit 33s cap]" : "");
  Serial.printf("[TIMING] record wall time = %lu ms (since Voice Detected)\n", millis() - tStart);

  // 只有一小下“咔哒”声（有效块太少）就不送云端，直接回到监听
  if (voicedChunks < 4) {
    Serial.println("[VAD] too short, ignored");
    sessState = SESS_AWAKE;                    // 仍在唤醒态，用户可继续说
    awakeUntil = millis() + AWAKE_TIMEOUT_MS;
    uiSetState(UI_READY, "正在聆听", "请说话");
    return;
  }

  gSilenceMs = 0;   // 清掉收尾倒计时，进入识别阶段
  uiSetState(UI_RECOGNIZE, "正在识别", "请稍等");
  unsigned long tAsr = millis();
  String asrText = callBaiduASR((const int16_t*)recordBuffer, bytesRead, 1537);
  Serial.printf("[TIMING] ASR(1537) = %lu ms\n", millis() - tAsr);
  Serial.printf("[ASR Result] %s\n", asrText.c_str());

  // 识别为空白（小语种/口音/太吵都可能）时，用英语模型(1737)再试一次
  if (asrText.length() == 0) {
    Serial.println("[ASR] empty, retry with dev_pid=1737");
    asrText = callBaiduASR((const int16_t*)recordBuffer, bytesRead, 1737);
    Serial.printf("[ASR Retry Result] %s\n", asrText.c_str());
  }

  // 成功条件：非空，且不是错误标记
  bool ok = asrText.length() > 0 &&
            asrText != "Error" &&
            asrText != "ASR Error" &&
            asrText != "Network Error" &&
            asrText != "No Token";
  if (ok) {
    uiSetState(UI_RECOGNIZE, "你说", asrText);
    uiSetState(UI_THINK, "正在思考", "请稍等");
    unsigned long tLlm = millis();
    String llmResponse = callLLM(asrText);
    Serial.printf("[TIMING] LLM = %lu ms\n", millis() - tLlm);
    Serial.printf("[LLM Response] %s\n", llmResponse.c_str());
    uiSetState(UI_SPEAK, "回答", llmResponse);
    if (llmResponse.length() > 0 && llmResponse != "LLM Error" && llmResponse != "Network Error") {
      uiSetState(UI_SPEAK, "正在回答", "播放中");
      // 整段回复都交给 TTS，由 speakTextBaidu 内部按句分段合成播放（不再截断文本）
      Serial.printf("[TTS] reply bytes=%d\n", (int)llmResponse.length());
      unsigned long tTts = millis();
      gCanBargeIn = true;          // 允许用户中途开口打断
      speakTextBaidu(llmResponse);
      gCanBargeIn = false;
      Serial.printf("[TIMING] TTS total = %lu ms | end-to-end = %lu ms\n", millis() - tTts, millis() - tStart);
    }
    if (!gBargeIn) delay(300);   // 被打断时用户正在说话，不能等待
  } else {
    uiSetState(UI_ERROR, "没听清", "请再说一次");
    Serial.printf("[ASR] failed: '%s'\n", asrText.c_str());
    // 打断进来的语音如果没听清，不要用喇叭再念一遍"没听清"（可能又盖住用户说话）
    if (!fromBarge) speakTextBaidu("我没听清，请再说一次");
    delay(300);
  }

  // 播放中被用户开口打断：不要丢掉刚说的话，立刻把它当成新指令接着处理。
  // recordBuffer 开头已经存着打断时捕获的语音(gBargeBytes)，loop() 会接手继续录。
  if (gBargeIn) {
    gBargeIn = false;
    lastInteractionEnd = millis() - 5000;   // 等同无冷却，马上响应
    sessState = SESS_AWAKE;
    awakeUntil = millis() + AWAKE_TIMEOUT_MS;
    gBargeAudioReady = true;
    uiSetState(UI_RECORD, "正在录音", "请说话");
    Serial.println("--- [Interaction End: barge-in, handle captured speech] ---\n");
    return;
  }

  // 清掉处理期间积压的 DMA 音频，避免旧数据再次触发
  {
    size_t n = 0;
    int16_t tmp[VAD_CHUNK_SAMPLES];
    for (int i = 0; i < 5; i++) {
      i2s_read(I2S_NUM_0, tmp, sizeof(tmp), &n, 10);
    }
  }

  lastInteractionEnd = millis();
  if (fromBarge) {
    // 打断来的话没识别出来：保持唤醒态继续听，不用再喊"哈喽"
    sessState = SESS_AWAKE;
    awakeUntil = millis() + AWAKE_TIMEOUT_MS;
    uiSetState(UI_READY, "正在聆听", "请说话");
    Serial.println("--- [Interaction End: barge input failed, stay awake] ---\n");
  } else {
    sessState = SESS_IDLE;
    uiSetState(UI_READY, "待唤醒", "请说 哈喽 唤醒");
    Serial.println("--- [Interaction End: back to idle] ---\n");
  }
}

void getBaiduToken() {
  WiFiClientSecure client;
  client.setInsecure();
  
  String url = "/oauth/2.0/token?grant_type=client_credentials&client_id=" + String(BAIDU_API_KEY) + "&client_secret=" + String(BAIDU_SECRET_KEY);
  
  if (client.connect("aip.baidubce.com", 443)) {
    client.println("POST " + url + " HTTP/1.1");
    client.println("Host: aip.baidubce.com");
    client.println("Content-Length: 0");
    client.println("Connection: close");
    client.println();

    String response = "";
    bool headerEnded = false;
    unsigned long deadline = millis() + 15000;
    while (client.connected() && millis() < deadline) {
      if (client.available()) {
        char c = client.read();
        if (!headerEnded) {
          if (response.endsWith("\r\n\r\n")) {
            headerEnded = true;
            response = "";
          }
          response += c;
        } else {
          response += c;
        }
      }
    }
    client.stop();

    // 百度返回 Transfer-Encoding: chunked，先解码再交给 JSON 解析
    String body = decodeChunkedBody(response);

    // ArduinoJson V7 用法
    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, body);
    
    // V7 中检查 key 是否存在
    if (!error && doc["access_token"].is<String>()) {
      baiduToken = doc["access_token"].as<String>();
      tokenExpireTime = millis() + 25UL * 24 * 60 * 60 * 1000;
      Serial.println("[Token] Success");
    } else {
      Serial.println("[Token] Failed");
      Serial.println(body);
    }
  }
}

String decodeChunkedBody(const String &raw) {
  // 已经是纯 JSON 就不处理
  if (raw.length() == 0 || raw[0] == '{') return raw;
  String decoded = "";
  int i = 0;
  while (i < (int)raw.length()) {
    int lineEnd = raw.indexOf("\r\n", i);
    if (lineEnd < 0) break;
    long chunkLen = strtol(raw.substring(i, lineEnd).c_str(), NULL, 16);
    if (chunkLen <= 0) break;
    int dataStart = lineEnd + 2;
    decoded += raw.substring(dataStart, dataStart + chunkLen);
    i = dataStart + chunkLen + 2;
  }
  return decoded;
}

String callBaiduASR(const int16_t *audioData, size_t audioLen, int devPid) {
  if (baiduToken.length() == 0) return "No Token";

  WiFiClientSecure client;
  client.setInsecure();

  // 手工拼 JSON，base64 音频直接追加。整条请求（长句可达 400KB+）放 PSRAM，
  // 不占内部 RAM，也避免 ArduinoJson / String 多次拷贝。
  String prefix = "{\"format\":\"pcm\",\"rate\":" + String(SAMPLE_RATE) +
                  ",\"channel\":1,\"cuid\":\"esp32s3_device\",\"token\":\"" + baiduToken +
                  "\",\"dev_pid\":" + String(devPid) + ",\"speech\":\"";
  size_t b64Len = ((audioLen + 2) / 3) * 4;
  String suffix = "\",\"len\":" + String((unsigned long)audioLen) + "}";
  size_t bodyLen = prefix.length() + b64Len + suffix.length();

  uint8_t *body = psramFound() ? (uint8_t*)ps_malloc(bodyLen + 1) : nullptr;
  if (!body) body = (uint8_t*)malloc(bodyLen + 1);
  if (!body) {
    Serial.printf("[ASR] out of memory bodyLen=%d heap=%d\n", (int)bodyLen, (int)ESP.getFreeHeap());
    return "ASR Error";
  }
  size_t off = 0;
  memcpy(body + off, prefix.c_str(), prefix.length());
  off += prefix.length();
  appendBase64To((char*)(body + off), (const uint8_t*)audioData, audioLen);
  off += b64Len;
  memcpy(body + off, suffix.c_str(), suffix.length());
  off += suffix.length();
  body[off] = 0;
  Serial.printf("[ASR] Request body len=%d (psram), free heap=%d\n", (int)off, (int)ESP.getFreeHeap());

  String result = "Network Error";

  if (client.connect("vop.baidu.com", 443)) {
    client.println("POST /server_api HTTP/1.1");
    client.println("Host: vop.baidu.com");
    client.println("Content-Type: application/json");
    client.println("Content-Length: " + String((unsigned long)off));
    client.println("Connection: close");
    client.println();
    unsigned long sendStart = millis();
    size_t sent = 0;
    while (sent < off) {
      size_t n = client.write(body + sent, off - sent);
      if (n == 0) {
        delay(10);
        if (millis() - sendStart > 60000) break;
        continue;
      }
      sent += n;
    }
    Serial.printf("[ASR] body sent %d/%d in %lu ms\n", (int)sent, (int)off, millis() - sendStart);

    String response = "";
    bool headerEnded = false;
    unsigned long deadline = millis() + 45000;
    while (client.connected() && millis() < deadline) {
      if (client.available()) {
        char c = client.read();
        if (!headerEnded) {
          if (response.endsWith("\r\n\r\n")) {
             headerEnded = true;
             response = "";
          }
          response += c;
        } else {
          response += c;
        }
      }
    }
    Serial.printf("[ASR] resp len=%d, timeout=%d\n", (int)response.length(), (int)(millis() >= deadline));
    client.stop();

    response = decodeChunkedBody(response);
    JsonDocument respDoc;
    DeserializationError error = deserializeJson(respDoc, response);
    if (!error && respDoc["err_no"] == 0) {
      String res = respDoc["result"][0].as<String>();
      if (res.length() == 0) {
        Serial.printf("[ASR] empty result, raw=%s\n", response.substring(0, 300).c_str());
      }
      result = res;
    } else {
      Serial.printf("[ASR] parseErr=%s, raw=%s\n", error.c_str(), response.substring(0, 300).c_str());
      result = "ASR Error";
    }
  }

  free(body);
  return result;
}

String callLLM(String userText) {
  WiFiClientSecure client;
  client.setInsecure();

  // 安全地解析 URL
  String urlStr = String(LLM_API_URL);
  // 移除可能存在的尾部斜杠或参数，确保我们只处理基础路径
  int protocolEnd = urlStr.indexOf("//") + 2;
  int hostStart = protocolEnd;
  int hostEnd = urlStr.indexOf("/", hostStart);
  
  String host = "";
  String path = "";
  
  if (hostEnd > 0) {
    host = urlStr.substring(hostStart, hostEnd);
    path = urlStr.substring(hostEnd);
  } else {
    host = urlStr.substring(hostStart);
    path = "/";
  }
  
  // 确保 path 以 /chat/completions 结尾
  if (!path.endsWith("/chat/completions")) {
    if (path.endsWith("/")) {
      path += "chat/completions";
    } else {
      path += "/chat/completions";
    }
  }

  Serial.printf("[LLM] Host: %s, Path: %s\n", host.c_str(), path.c_str());

  JsonDocument doc;
  doc["model"] = LLM_MODEL;
  JsonArray messages = doc["messages"].to<JsonArray>();
  JsonObject msg = messages.add<JsonObject>();
  msg["role"] = "user";
  msg["content"] = userText;

  String requestBody;
  serializeJson(doc, requestBody);

  if (client.connect(host.c_str(), 443)) {
    client.println("POST " + path + " HTTP/1.1");
    client.println("Host: " + host);
    client.println("Authorization: Bearer " + String(LLM_API_KEY));
    client.println("Content-Type: application/json");
    client.println("Content-Length: " + String(requestBody.length()));
    client.println("Connection: close");
    client.println();
    client.print(requestBody);

    String response = "";
    bool headerEnded = false;
    unsigned long deadline = millis() + 30000;
    while (client.connected() && millis() < deadline) {
      if (client.available()) {
        char c = client.read();
        if (!headerEnded) {
          if (response.endsWith("\r\n\r\n")) {
             headerEnded = true;
             response = "";
          }
          response += c;
        } else {
          response += c;
        }
      }
    }
    Serial.printf("[LLM] resp len=%d, timeout=%d\n", (int)response.length(), (int)(millis() >= deadline));
    client.stop();

    response = decodeChunkedBody(response);
    JsonDocument respDoc;
    DeserializationError error = deserializeJson(respDoc, response);
    
    // V7 检查数组是否存在且非空
    if (!error && respDoc["choices"].is<JsonArray>() && respDoc["choices"].size() > 0) {
      return respDoc["choices"][0]["message"]["content"].as<String>();
    }
    
    // 打印错误以便调试
    if (respDoc["error"].is<JsonObject>()) {
       Serial.printf("[LLM API Error] %s\n", respDoc["error"]["message"].as<String>().c_str());
    }
    
    return "LLM Error";
  }
  return "Network Error";
}

String base64Encode(const uint8_t *data, size_t length) {
  static const char* BASE64_CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String result;
  result.reserve((length + 2) / 3 * 4);

  for (size_t i = 0; i < length; i += 3) {
    uint32_t octet_a = i < length ? data[i] : 0;
    uint32_t octet_b = i + 1 < length ? data[i + 1] : 0;
    uint32_t octet_c = i + 2 < length ? data[i + 2] : 0;
    uint32_t triple = (octet_a << 16) | (octet_b << 8) | octet_c;

    result += BASE64_CHARS[(triple >> 18) & 0x3F];
    result += BASE64_CHARS[(triple >> 12) & 0x3F];
    result += (i + 1 < length) ? BASE64_CHARS[(triple >> 6) & 0x3F] : '=';
    result += (i + 2 < length) ? BASE64_CHARS[triple & 0x3F] : '=';
  }
  return result;
}

void appendBase64(String &out, const uint8_t *data, size_t length) {
  static const char* BASE64_CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (size_t i = 0; i < length; i += 3) {
    uint32_t octet_a = i < length ? data[i] : 0;
    uint32_t octet_b = i + 1 < length ? data[i + 1] : 0;
    uint32_t octet_c = i + 2 < length ? data[i + 2] : 0;
    uint32_t triple = (octet_a << 16) | (octet_b << 8) | octet_c;

    out += BASE64_CHARS[(triple >> 18) & 0x3F];
    out += BASE64_CHARS[(triple >> 12) & 0x3F];
    out += (i + 1 < length) ? BASE64_CHARS[(triple >> 6) & 0x3F] : '=';
    out += (i + 2 < length) ? BASE64_CHARS[triple & 0x3F] : '=';
  }
}

// 直接把 base64 编码写进目标缓冲区（不经过 String，省一次大内存拷贝）
void appendBase64To(char *out, const uint8_t *data, size_t length) {
  static const char* BASE64_CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t o = 0;
  for (size_t i = 0; i < length; i += 3) {
    uint32_t octet_a = data[i];
    uint32_t octet_b = (i + 1 < length) ? data[i + 1] : 0;
    uint32_t octet_c = (i + 2 < length) ? data[i + 2] : 0;
    uint32_t triple = (octet_a << 16) | (octet_b << 8) | octet_c;

    out[o++] = BASE64_CHARS[(triple >> 18) & 0x3F];
    out[o++] = BASE64_CHARS[(triple >> 12) & 0x3F];
    out[o++] = (i + 1 < length) ? BASE64_CHARS[(triple >> 6) & 0x3F] : '=';
    out[o++] = (i + 2 < length) ? BASE64_CHARS[triple & 0x3F] : '=';
  }
}

// ================= 百度 TTS（文字转语音）流式播放 =================
String urlEncode(const String &s) {
  const char *hex = "0123456789ABCDEF";
  String out;
  out.reserve(s.length() * 3);
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 0x0F];
    }
  }
  return out;
}

// TTS 音频缓冲：每段 PCM 先整块下载到 PSRAM，再一次性本地播放。
// 之前边下边播，TLS 解密/WiFi 抖动会让 I2S DMA 断粮（8×64 采样只有 32ms 缓冲），
// DMA 欠载时硬件会重复/毛刺输出，听感就是语音里夹着杂音。
// 现在按文本长度估算上限动态分配，并在播放当前段时用后台任务提前合成下一段。
#define TTS_PCM_CAP_HEAP   (200 * 1024)    // 没有 PSRAM 时退回内部 RAM 200KB（约 6 秒）
volatile bool gTtsAbort = false;          // 置 true 让正在下载的 TTS 请求尽快放弃

static void pcmCopyIn(uint8_t *dst, size_t cap, size_t *len, const uint8_t *src, size_t n) {
  if (!dst || *len >= cap) return;
  if (*len + n > cap) n = cap - *len;
  memcpy(dst + *len, src, n);
  *len += n;
}

// 把整块数据完整写进 I2S1：i2s_write 可能短写（只写一部分），
// 少写就会缺样/后续 16bit 采样错位 → 杂音，所以循环补写直到写完。
static bool spkWriteAll(const uint8_t *d, size_t n, size_t *totalOut, unsigned long *maxBlockMs) {
  if (n & 1) n &= ~(size_t)1;
  size_t off = 0;
  int retries = 0;
  while (off < n) {
    size_t w = 0;
    unsigned long t0 = millis();
    esp_err_t err = i2s_write(I2S_NUM_1, d + off, n - off, &w, portMAX_DELAY);
    unsigned long dt = millis() - t0;
    if (maxBlockMs && dt > *maxBlockMs) *maxBlockMs = dt;
    if (err != ESP_OK) return false;
    if (w == 0) {
      if (++retries > 100) return false;
      delay(1);
      continue;
    }
    retries = 0;
    off += w;
    if (totalOut) *totalOut += w;
  }
  return true;
}

// 请求百度 TTS 并下载整段 PCM 到新分配的缓冲区（PSRAM 优先）。
// 成功返回 true，*outBuf 由调用方 free()；被 gTtsAbort 取消或出错返回 false。
static bool ttsFetchPcm(const String &text, uint8_t **outBuf, size_t *outLen) {
  *outBuf = nullptr;
  *outLen = 0;
  if (text.length() == 0 || baiduToken.length() == 0) return false;

  String postData = "tex=" + urlEncode(text) +
                    "&tok=" + baiduToken +
                    "&cuid=" + String(BAIDU_APP_ID) +
                    "&ctp=1&lan=zh&spd=5&pit=5&vol=6&per=0&aue=4"; // aue=4: 原始 pcm-16k 16bit 单声道（aue=3 返回的是 mp3，不能直接给 I2S）

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(10);
  if (!client.connect("tsn.baidu.com", 443)) {
    Serial.println("[TTS] connect failed");
    return false;
  }

  client.println("POST /text2audio HTTP/1.1");
  client.println("Host: tsn.baidu.com");
  client.println("Content-Type: application/x-www-form-urlencoded");
  client.println("Content-Length: " + String(postData.length()));
  client.println("Connection: close");
  client.println();
  client.print(postData);
  Serial.printf("[TTS] request len=%d\n", (int)postData.length());

  // ---- 读响应头 ----
  String header = "";
  unsigned long deadline = millis() + 15000;
  bool gotHeader = false;
  while (client.connected() && millis() < deadline) {
    if (gTtsAbort) { client.stop(); return false; }
    if (client.available()) {
      char c = client.read();
      header += c;
      if (header.endsWith("\r\n\r\n")) { gotHeader = true; break; }
    } else {
      delay(1);
    }
  }
  if (!gotHeader) {
    Serial.println("[TTS] no response header");
    client.stop();
    return false;
  }
  bool chunked = header.indexOf("chunked") >= 0 || header.indexOf("Chunked") >= 0;
  bool isJson = header.indexOf("json") >= 0 || header.indexOf("JSON") >= 0;
  int hdrEnd = header.indexOf("\r\n");
  Serial.printf("[TTS] %s | chunked=%d json=%d\n",
                header.substring(0, hdrEnd > 0 ? hdrEnd : 40).c_str(), chunked, isJson);

  if (isJson) {
    // 出错时百度返回 JSON（例如 token 失效 / 参数错误）
    String body = "";
    deadline = millis() + 3000;
    while ((client.connected() || client.available()) && millis() < deadline) {
      if (client.available()) body += (char)client.read();
      else delay(1);
    }
    client.stop();
    Serial.printf("[TTS] API error: %s\n", body.substring(0, 300).c_str());
    return false;
  }

  // 按文本长度估算 PCM 上限：16k/16bit/单声道 ≈ 32KB/s，正常语速 1 个汉字约 0.2s（约 6.4KB），
  // 取 14KB/汉字 + 64KB 余量（约 2 倍冗余），避免长段被截断，也不再无脑占 3MB。
  size_t pcmCap;
  if (psramFound()) {
    size_t estChars = text.length() / 3;
    if (estChars < 8) estChars = 8;
    pcmCap = estChars * 14000 + 65536;
    if (pcmCap > (size_t)(2 * 1024 * 1024 + 512 * 1024)) pcmCap = 2 * 1024 * 1024 + 512 * 1024;
  } else {
    pcmCap = TTS_PCM_CAP_HEAP;
  }
  uint8_t *pcmBuf = psramFound() ? (uint8_t*)ps_malloc(pcmCap) : nullptr;
  if (!pcmBuf) {
    // PSRAM 分配失败就退回内部 RAM
    pcmCap = TTS_PCM_CAP_HEAP;
    pcmBuf = (uint8_t*)malloc(pcmCap);
  }
  if (!pcmBuf) {
    Serial.printf("[TTS] out of memory (psram=%d free=%d)\n", (int)psramFound(), (int)ESP.getFreeHeap());
    client.stop();
    return false;
  }
  size_t pcmLen = 0;
  Serial.printf("[TTS] downloading cap=%d, psram=%d\n", (int)pcmCap, (int)psramFound());

  unsigned long dlStart = millis();
  uint8_t buf[512];

  if (chunked) {
    while (true) {
      if (gTtsAbort) break;
      // 读 chunk 长度行
      String line = "";
      deadline = millis() + 8000;
      while (millis() < deadline) {
        if (gTtsAbort) break;
        if (client.available()) {
          char c = client.read();
          if (c == '\n') break;
          if (c != '\r') line += c;
        } else if (!client.connected()) {
          break;
        } else {
          delay(1);
        }
      }
      if (gTtsAbort) break;
      if (line.length() == 0) break;
      long chunkLen = strtol(line.c_str(), NULL, 16);
      if (chunkLen <= 0) break;

      long remaining = chunkLen;
      while (remaining > 0 && pcmLen < pcmCap) {
        if (gTtsAbort) break;
        size_t want = remaining > (long)sizeof(buf) ? sizeof(buf) : (size_t)remaining;
        size_t got = 0;
        deadline = millis() + 10000;
        while (got < want && millis() < deadline) {
          if (gTtsAbort) break;
          int av = client.available();
          if (av <= 0) {
            if (!client.connected()) break;
            delay(1);
            continue;
          }
          size_t toRead = (size_t)av < (want - got) ? (size_t)av : (want - got);
          int r = client.read(buf + got, toRead);
          if (r > 0) got += r;
        }
        if (gTtsAbort || got == 0) break;
        pcmCopyIn(pcmBuf, pcmCap, &pcmLen, buf, got);
        remaining -= got;
      }
      if (gTtsAbort) break;
      // 吃掉 chunk 末尾的 \r\n
      deadline = millis() + 200;
      while (millis() < deadline) {
        if (client.available()) {
          char c = client.read();
          if (c == '\n') break;
        } else if (!client.connected()) {
          break;
        } else {
          delay(1);
        }
      }
    }
  } else {
    // 非 chunked：一直读到连接关闭
    unsigned long idle = millis();
    while ((client.connected() || client.available()) && pcmLen < pcmCap) {
      if (gTtsAbort) break;
      int av = client.available();
      if (av <= 0) {
        if (millis() - idle > 8000) break;
        delay(1);
        continue;
      }
      size_t toRead = (size_t)av < sizeof(buf) ? (size_t)av : sizeof(buf);
      int r = client.read(buf, toRead);
      if (r > 0) {
        pcmCopyIn(pcmBuf, pcmCap, &pcmLen, buf, (size_t)r);
        idle = millis();
      }
    }
  }
  client.stop();
  if (gTtsAbort || pcmLen < 2) {
    if (gTtsAbort) Serial.println("[TTS] fetch aborted");
    free(pcmBuf);
    return false;
  }
  bool hitCap = (pcmLen >= pcmCap);
  Serial.printf("[TTS] downloaded %d bytes in %lu ms%s\n", (int)pcmLen, millis() - dlStart,
                hitCap ? " [HIT CAP - audio truncated]" : "");
  *outBuf = pcmBuf;
  *outLen = pcmLen;
  return true;
}

// 播放一段 PCM（内部会停麦防 PDM 耦合、按需启动/停放功放、补尾静音并恢复麦克风）
static bool ttsPlayChunkPcm(const uint8_t *pcm, size_t len) {
  if (!pcm || len < 2) return false;
  bool played = false;

  // 播放期间先停掉麦克风 I2S0：PDM 时钟(42)是 MHz 级方波，一直打会耦合进功放输入，
  // 听感就是语音里混着沙沙/电流声；同时停掉 RX DMA 也少一份总线争用。
  i2s_stop(I2S_NUM_0);

  speakerStart();

  // 从 PSRAM 直接喂 i2s_write 时，PSRAM 缓存未命中会让 CPU 停顿、DMA 断粮；
  // 统一先拷贝到内部 RAM 的 4KB 缓冲（128ms）再写。
  static uint8_t playBuf[4096];

  size_t pos = 0;
  size_t wrote = 0;
  unsigned long maxBlock = 0;
  const size_t CHUNK = sizeof(playBuf);

  while (pos + CHUNK <= len) {
    memcpy(playBuf, pcm + pos, CHUNK);
    spkWriteAll(playBuf, CHUNK, &wrote, &maxBlock);
    pos += CHUNK;
  }
  size_t remBytes = (len - pos) & ~(size_t)1;   // 只写偶数，保持 16bit 对齐
  if (remBytes > 0) {
    memcpy(playBuf, pcm + pos, remBytes);
    spkWriteAll(playBuf, remBytes, &wrote, &maxBlock);
    pos += remBytes;
  }

  // 补 120ms 静音把 DMA 里的尾巴推出去，再停功放
  int16_t silence[960] = {0};
  size_t wtmp = 0;
  i2s_write(I2S_NUM_1, silence, sizeof(silence), &wtmp, portMAX_DELAY);
  delay(150);
  speakerStop();

  // 恢复麦克风，清掉播放期间 DMA 里可能积压的杂音，避免播完立刻误触发
  i2s_start(I2S_NUM_0);
  i2s_zero_dma_buffer(I2S_NUM_0);

  played = wrote > 0;
  Serial.printf("[TTS] played pcm=%d bytes, maxWriteBlock=%lu ms\n", (int)wrote, maxBlock);
  return played;
}

// ---- 后台预取下一段：播放当前段的同时合成下一段，段间不再等网络 ----
struct TtsPrefetchJob {
  volatile bool running;
  volatile bool done;
  volatile bool ok;
  String text;
  uint8_t *buf;
  size_t len;
};
static TtsPrefetchJob gPrefetch = {false, true, false, "", nullptr, 0};

static void ttsPrefetchTask(void *param) {
  TtsPrefetchJob *job = (TtsPrefetchJob *)param;
  uint8_t *b = nullptr;
  size_t l = 0;
  bool ok = ttsFetchPcm(job->text, &b, &l);
  job->buf = b;
  job->len = l;
  job->ok = ok;
  __sync_synchronize();
  job->running = false;
  job->done = true;
  vTaskDelete(NULL);
}

static void ttsStartPrefetch(const String &text) {
  gPrefetch.text = text;
  gPrefetch.buf = nullptr;
  gPrefetch.len = 0;
  gPrefetch.ok = false;
  gPrefetch.done = false;
  gPrefetch.running = true;
  __sync_synchronize();
  // 固定在 core0 跑 HTTPS，把 core1 留给 I2S 播放；栈要够 TLS 握手用
  BaseType_t r = xTaskCreatePinnedToCore(ttsPrefetchTask, "ttsPre", 12288, &gPrefetch, 1, NULL, 0);
  if (r != pdPASS) {
    Serial.println("[TTS] prefetch task create failed");
    gPrefetch.running = false;
    gPrefetch.done = true;
  }
}

// 等待后台预取结束并释放没用上的 PCM。取消靠 gTtsAbort，任务在下载循环里
// 每轮都会检查，一般几毫秒内退出；正常播放时任务早已完成，这里几乎不等待。
static void ttsFinishPrefetch(bool freeBuf) {
  gTtsAbort = true;
  unsigned long deadline = millis() + 20000;
  while (gPrefetch.running && millis() < deadline) delay(2);
  if (freeBuf && !gPrefetch.running && gPrefetch.buf) {
    free(gPrefetch.buf);
    gPrefetch.buf = nullptr;
    gPrefetch.len = 0;
  }
  gPrefetch.done = true;
}

// ---- 文本分块：把整段回复按"意思完整的句子"切成尽量大的块 ----
// 之前切成 6~14 字一小段，一是段间要重新联网合成（每段一次 TLS 握手 + 下载）、
// 二是每段之间都要开麦听 480ms 打断，导致一句话被切成好几截、停顿明显。
// 现在：单块最多约 60 个汉字（180 字节，约 10~14 秒语音），短句合并、长句只在
// 句末/逗号处切；一般回复 1 块直接连续念完，长回复也只在自然的句子停顿处开口。
#define TTS_CHUNK_MAX_BYTES 180   // 约 60 个汉字
#define TTS_CHUNK_MIN_BYTES 24    // 约 8 个汉字：短于此尽量和相邻短句合并

enum PunctKind { PK_NONE = 0, PK_SENTENCE, PK_CLAUSE };

static uint32_t utf8DecodeAt(const String &s, int i, int *charLen) {
  int n = s.length();
  uint8_t c = (uint8_t)s[i];
  if (c < 0x80) { *charLen = 1; return c; }
  if ((c & 0xE0) == 0xC0 && i + 1 < n) {
    *charLen = 2;
    return ((uint32_t)(c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F);
  }
  if ((c & 0xF0) == 0xE0 && i + 2 < n) {
    *charLen = 3;
    return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)((uint8_t)s[i + 1] & 0x3F) << 6) |
           ((uint8_t)s[i + 2] & 0x3F);
  }
  if ((c & 0xF8) == 0xF0 && i + 3 < n) {
    *charLen = 4;
    return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)((uint8_t)s[i + 1] & 0x3F) << 12) |
           ((uint32_t)((uint8_t)s[i + 2] & 0x3F) << 6) | ((uint8_t)s[i + 3] & 0x3F);
  }
  *charLen = 1;
  return c;
}

static PunctKind punctKind(uint32_t cp) {
  switch (cp) {
    case 0x3002:   // 。
    case 0xFF01:   // ！
    case 0xFF1F:   // ？
    case 0xFF1B:   // ；
    case 0x2026:   // …
    case '!': case '?': case ';': case '.':
    case '\n': case '\r':
      return PK_SENTENCE;
    case 0xFF0C:   // ，
    case 0x3001:   // 、
    case 0xFF1A:   // ：
    case ',': case ':':
      return PK_CLAUSE;
    default:
      return PK_NONE;
  }
}

// 去掉 Markdown 装饰符号，避免 TTS 念出"星号/井号"；换行保留（当句子边界）
static String sanitizeTtsText(const String &in) {
  String out;
  out.reserve(in.length());
  for (int i = 0; i < (int)in.length(); i++) {
    char c = in[i];
    if (c == '*' || c == '#' || c == '`' || c == '\r') continue;
    out += c;
  }
  out.trim();
  return out;
}

// 是否全是标点/空白（这种"句子"没内容，不送 TTS）
static bool isPunctOnly(const String &s) {
  int i = 0, n = s.length();
  while (i < n) {
    int clen = 1;
    uint32_t cp = utf8DecodeAt(s, i, &clen);
    if (clen < 1) clen = 1;
    if (cp != ' ' && cp != '\t' && cp != '\n' && punctKind(cp) == PK_NONE) return false;
    i += clen;
  }
  return true;
}

// 按标点切原子片段：sentenceOnly=true 只在句末标点切，false 在逗号等分句标点也切。
// 连续标点（如"！？"、"……"）不拆开，跟着前一个片段走。
static void splitByPunct(const String &s, bool sentenceOnly, std::vector<String> &out) {
  String cur;
  int i = 0, n = s.length();
  while (i < n) {
    int clen = 1;
    uint32_t cp = utf8DecodeAt(s, i, &clen);
    if (clen < 1) clen = 1;
    for (int k = 0; k < clen && i + k < n; k++) cur += s[i + k];
    PunctKind pk = punctKind(cp);
    i += clen;
    bool cut = sentenceOnly ? (pk == PK_SENTENCE) : (pk != PK_NONE);
    if (cut) {
      if (i < n) {
        int nl = 1;
        uint32_t ncp = utf8DecodeAt(s, i, &nl);
        if (punctKind(ncp) != PK_NONE) continue;   // 连续标点，先不切
      }
      cur.trim();
      if (cur.length() > 0 && !isPunctOnly(cur)) out.push_back(cur);
      cur = "";
    }
  }
  cur.trim();
  if (cur.length() > 0 && !isPunctOnly(cur)) out.push_back(cur);
}

// 没有标点可切的超长片段：按 UTF-8 字符边界硬切，保证每块 <= maxBytes
static void hardCutByChars(const String &s, int maxBytes, std::vector<String> &out) {
  String cur;
  int i = 0, n = s.length();
  while (i < n) {
    int clen = 1;
    utf8DecodeAt(s, i, &clen);
    if (clen < 1) clen = 1;
    if (cur.length() > 0 && cur.length() + clen > maxBytes) {
      out.push_back(cur);
      cur = "";
    }
    for (int k = 0; k < clen && i + k < n; k++) cur += s[i + k];
    i += clen;
  }
  if (cur.length() > 0) out.push_back(cur);
}

// 单个超长句子：优先在逗号/顿号处切，再尽量合并成不超过 maxBytes 的块
static void splitLongSentence(const String &s, int maxBytes, std::vector<String> &out) {
  std::vector<String> clauses;
  splitByPunct(s, false, clauses);
  String cur;
  for (size_t k = 0; k < clauses.size(); k++) {
    const String &cl = clauses[k];
    if (cl.length() > maxBytes) {
      if (cur.length() > 0) { out.push_back(cur); cur = ""; }
      hardCutByChars(cl, maxBytes, out);
      continue;
    }
    if (cur.length() == 0) {
      cur = cl;
    } else if (cur.length() >= TTS_CHUNK_MIN_BYTES && cur.length() + cl.length() > maxBytes) {
      out.push_back(cur);
      cur = cl;
    } else {
      cur += cl;
    }
  }
  if (cur.length() > 0) out.push_back(cur);
}

static std::vector<String> splitTtsChunks(const String &full) {
  std::vector<String> sentences;
  splitByPunct(full, true, sentences);

  std::vector<String> chunks;
  String cur;
  for (size_t i = 0; i < sentences.size(); i++) {
    const String &s = sentences[i];
    if (s.length() > TTS_CHUNK_MAX_BYTES) {
      // 这一句自己就超长：先把已攒的短句处理掉，再单独切这一句
      std::vector<String> sub;
      splitLongSentence(s, TTS_CHUNK_MAX_BYTES, sub);
      if (cur.length() > 0) {
        if (sub.size() > 0 && cur.length() < TTS_CHUNK_MIN_BYTES) {
          sub[0] = cur + sub[0];   // 零碎短句搭到长句第一块上，别单独成段
        } else {
          chunks.push_back(cur);
        }
        cur = "";
      }
      for (size_t k = 0; k + 1 < sub.size(); k++) chunks.push_back(sub[k]);
      if (sub.size() > 0) cur = sub.back();
    } else {
      if (cur.length() == 0) {
        cur = s;
      } else if (cur.length() >= TTS_CHUNK_MIN_BYTES && cur.length() + s.length() > TTS_CHUNK_MAX_BYTES) {
        chunks.push_back(cur);
        cur = s;
      } else {
        cur += s;
      }
    }
  }
  if (cur.length() > 0) chunks.push_back(cur);
  return chunks;
}

// 分段间隙检测用户是否开口（打断）。仅在 AI 回复播放期间调用。
// 播放时麦克风是关的（防 PDM 时钟耦合杂音），所以只能在两段音频之间开麦采样约 480ms。
// 返回 0 = 没人说话；返回 >0 = 检测到开口，已经录到的字节数存在 recordBuffer 开头。
// 判据：块内超阈值采样点占比 >=8% 才算有声块（抗噪声尖峰），12 块(480ms)里至少 4 块有声。
static size_t bargeInListenCapture() {
  const int WINDOW = 12;          // 12 块 * 40ms = 480ms 听音窗
  const int NEED_VOICED = 4;      // 至少 4 块(160ms)像人声
  const int RATIO_BARGE = 8;      // 占比阈值 8%（比常规 VAD 的 3% 严，噪声很难过）
  int voiced = 0;
  size_t total = 0;
  static int16_t buf[VAD_CHUNK_SAMPLES];
  for (int i = 0; i < WINDOW && total + VAD_CHUNK_BYTES <= BUFFER_SIZE; i++) {
    size_t n = 0;
    esp_err_t e = i2s_read(I2S_NUM_0, buf, VAD_CHUNK_BYTES, &n, 60);
    if (e != ESP_OK || n < VAD_CHUNK_BYTES) continue;
    memcpy(recordBuffer + total, buf, n);   // 先存下来，万一判定为开口就能直接当指令用
    total += n;
    int vc = chunkVoicedCount(buf, n / 2, voiceThreshold);
    if ((long)vc * 100 >= (long)(n / 2) * RATIO_BARGE) {
      voiced++;
      if (voiced >= NEED_VOICED) return total;   // 确认有人开口
    }
  }
  return 0;
}

bool speakTextBaidu(const String &text) {
  String full = sanitizeTtsText(text);
  if (full.length() == 0 || baiduToken.length() == 0) return false;

  std::vector<String> chunks = splitTtsChunks(full);
  if (chunks.empty()) return false;
  Serial.printf("[TTS] reply=%d bytes -> %d chunk(s) (max=%d bytes)\n",
                (int)full.length(), (int)chunks.size(), TTS_CHUNK_MAX_BYTES);
  for (size_t i = 0; i < chunks.size(); i++) {
    Serial.printf("[TTS] chunk%u len=%d\n", (unsigned)i, (int)chunks[i].length());
  }

  gTtsAbort = false;
  uint8_t *curBuf = nullptr;
  size_t curLen = 0;
  unsigned long tFetch = millis();
  if (!ttsFetchPcm(chunks[0], &curBuf, &curLen)) {
    Serial.println("[TTS] chunk0 fetch failed");
    return false;
  }
  Serial.printf("[TTS] chunk0 ready in %lu ms, pcm=%d bytes\n", millis() - tFetch, (int)curLen);

  bool any = false;
  size_t idx = 0;

  while (idx < chunks.size()) {
    // 播放当前段的同时，后台先把下一段合成好：段间只剩很短的听音窗，不再干等网络
    bool prefetchStarted = false;
    if (idx + 1 < chunks.size()) {
      ttsStartPrefetch(chunks[idx + 1]);
      prefetchStarted = true;
    }

    bool played = ttsPlayChunkPcm(curBuf, curLen);
    free(curBuf);
    curBuf = nullptr;
    curLen = 0;
    any = any || played;
    idx++;

    if (idx >= chunks.size()) break;

    // ---- 段间听音窗：约 480ms，判断用户是否开口打断 ----
    if (gCanBargeIn) {
      size_t cap = bargeInListenCapture();
      if (cap > 0) {
        Serial.printf("[BARGE-IN] user spoke, stop remaining chunks (captured %d ms)\n",
                      (int)(cap / 2 / (SAMPLE_RATE / 1000)));
        gBargeIn = true;
        gBargeBytes = cap;
        if (prefetchStarted) ttsFinishPrefetch(true);
        break;
      }
    }

    // 取下一段：正常情况下后台早已合成完，这里几乎不等待
    if (prefetchStarted) {
      unsigned long tWait = millis();
      while (!gPrefetch.done) delay(2);
      if (gPrefetch.ok && gPrefetch.buf) {
        curBuf = gPrefetch.buf;
        curLen = gPrefetch.len;
        gPrefetch.buf = nullptr;
        gPrefetch.len = 0;
      } else {
        // 预取失败：释放残留、清掉取消标记，同步重试一次
        ttsFinishPrefetch(true);
        gTtsAbort = false;
        delay(300);
        if (!ttsFetchPcm(chunks[idx], &curBuf, &curLen)) {
          Serial.printf("[TTS] chunk%u fetch failed, stop remaining\n", (unsigned)idx);
          break;
        }
      }
      Serial.printf("[TTS] chunk%u ready (prefetch wait %lu ms), pcm=%d bytes\n",
                    (unsigned)idx, millis() - tWait, (int)curLen);
    }
  }
  return any;
}

// ================= OLED 屏幕驱动 =================
void initScreen() {
  Wire.begin(I2C_SDA, I2C_SCL);
  Serial.printf("[Screen] I2C init: SDA=%d, SCL=%d\n", I2C_SDA, I2C_SCL);

  // 扫描 I2C 总线，打印发现的设备地址（0x3C/0x3D 都是 SH1106 常见地址）
  Serial.print("[Screen] I2C devices:");
  bool foundAny = false;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf(" 0x%02X", addr);
      foundAny = true;
    }
  }
  if (!foundAny) Serial.print(" NONE");
  Serial.println();

  // 优先用 0x3C，失败再试 0x3D
  uint8_t oledAddr = 0x3C;
  if (!display.begin(oledAddr, true)) {
    Serial.println("[Screen] 0x3C failed, retry 0x3D...");
    oledAddr = 0x3D;
    if (!display.begin(oledAddr, true)) {
      Serial.println("[ERROR] OLED init FAILED at 0x3C and 0x3D. Check wiring!");
      screenOK = false;
      return;
    }
  }

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SH110X_WHITE);
  display.setCursor(0, 0);
  display.display();
  screenOK = true;
  Serial.printf("[Screen] OK, address=0x%02X\n", oledAddr);
}

// 设置当前 UI 状态（只改状态变量，实际绘制由 uiTask 完成，避免多任务抢 I2C）
void uiSetState(UIState st, const String &label, const String &detail, const String &detail2) {
  uiState = st;
  uiLabel = label;
  uiDetail = detail;
  uiDetail2 = detail2;
}

// 兼容旧调用：直接把文字塞进当前状态
void screenShow(const String &line1, const String &line2, const String &line3) {
  uiSetState(uiState, line1, line2, line3);
}

// ---- 中文混排绘制 ----
// 字库查询：二分查找 Unicode 在 CN_FONT_UNI 中的下标（未收录返回 -1）
static int findCnGlyph(uint32_t cp) {
  if (cp > 0xFFFF) return -1;
  int lo = 0, hi = CN_FONT_COUNT - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint16_t v = CN_FONT_UNI[mid];
    if (v == cp) return mid;
    if (v < cp) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}

// 混排绘制：ASCII 用 Adafruit 自带 6x8 字体，中文用 12x12 点阵，到达屏边自动截断。
// 返回绘制结束时的 x 坐标。
static int drawMixedText(int x, int y, const String &s, uint16_t color) {
  if (!screenOK) return x;
  display.setTextSize(1);
  display.setTextColor(color);
  const int n = (int)s.length();
  int i = 0;
  while (i < n && x < SCREEN_WIDTH) {
    uint8_t c = (uint8_t)s[i];
    if (c < 0x80) {
      if (c >= 32) {
        display.setCursor(x, y + 2);
        display.write(c);
        x += 6;
      }
      i++;
      continue;
    }
    // UTF-8 解码
    uint32_t cp = 0;
    int extra = 0;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
    else { i++; continue; }
    bool bad = false;
    for (int k = 1; k <= extra; k++) {
      if (i + k >= n || ((uint8_t)s[i + k] & 0xC0) != 0x80) { bad = true; break; }
      cp = (cp << 6) | ((uint8_t)s[i + k] & 0x3F);
    }
    if (bad) break;
    i += extra + 1;
    if (cp < 0x80) {           // 理论上不会到这里，兜底当 ASCII
      display.setCursor(x, y + 2);
      display.write((char)cp);
      x += 6;
      continue;
    }
    if (x + CN_FONT_W > SCREEN_WIDTH) break;
    int idx = findCnGlyph(cp);
    if (idx >= 0) {
      const uint8_t *bmp = CN_FONT_BMP + (size_t)idx * CN_FONT_BYTES;
      for (int row = 0; row < CN_FONT_H; row++) {
        uint16_t bits = ((uint16_t)bmp[row * 2] << 8) | bmp[row * 2 + 1];
        for (int col = 0; col < CN_FONT_W; col++) {
          if (bits & (0x8000 >> col)) display.drawPixel(x + col, y + row, color);
        }
      }
    } else {
      // 字库未收录：画个空心方块占位，不崩
      display.drawRect(x + 1, y + 2, 10, 9, color);
    }
    x += CN_FONT_W;
  }
  return x;
}

// ---- 绘制辅助 ----

// 顶部区（y=0..25）：左侧标题 + 状态灯，右侧动画（黑底白字，不再用反白条）
static void drawHeader() {
  drawMixedText(6, 7, "语音助手", SH110X_WHITE);
  // 标题右侧状态灯：Ready=实心圆，其他=空心圆
  int lx = 60, ly = 13;
  if (uiState == UI_READY) {
    display.fillCircle(lx, ly, 3, SH110X_WHITE);
  } else {
    display.drawCircle(lx, ly, 3, SH110X_WHITE);
  }
}

// 底部文字区：主标题(y=31) + 副信息(y=47)，行距 16px，底部留 5 行空白不贴屏底
static void drawTextArea() {
  if (uiLabel.length()) drawMixedText(0, 31, uiLabel, SH110X_WHITE);

  String sub;
  // 录音中：即时显示收尾倒计时，让用户清楚"还有多久开始处理"
  if (uiState == UI_RECORD) {
    if (gSilenceMs >= (unsigned long)REC_END_SILENCE_MS) {
      sub = "处理中…";
    } else if (gSilenceMs > 150) {
      int remain = (int)(REC_END_SILENCE_MS - gSilenceMs);
      char buf[32];
      snprintf(buf, sizeof(buf), "还有 %d.%d 秒", remain / 1000, (remain % 1000) / 100);
      sub = buf;
    } else {
      sub = "请说话…";
    }
  } else {
    sub = uiDetail;
    if (uiDetail2.length()) {
      if (sub.length()) sub += " ";
      sub += uiDetail2;
    }
  }
  if (sub.length()) drawMixedText(0, 47, sub, SH110X_WHITE);
}

// 顶部右侧动画区（y=0..25）：按状态画不同动画
static void drawAnimation(unsigned long t) {
  const int cx = 98;   // 动画区中心在右侧
  const int cy = 12;

  switch (uiState) {
    case UI_BOOT:
    case UI_WIFI:
    case UI_CALIB:
    case UI_TOKEN: {
      // 启动类：旋转的齿轮点阵（8 个点绕圈，头部点亮）
      int head = (t / 120) % 8;
      for (int i = 0; i < 8; i++) {
        float a = i * 2 * PI / 8 - PI / 2;
        int x = cx + (int)(10 * cos(a));
        int y = cy + (int)(10 * sin(a));
        int d = (i - head + 8) % 8;
        if (d < 3) display.fillCircle(x, y, d == 0 ? 3 : 2, SH110X_WHITE);
        else display.drawPixel(x, y, SH110X_WHITE);
      }
      // 中心方块
      display.fillRect(cx - 3, cy - 3, 6, 6, SH110X_WHITE);
      break;
    }
    case UI_READY: {
      // 待说话：呼吸圆 + 声波弧线
      int r = 4 + (int)(3 * (sin(t / 300.0) + 1) / 2);  // 4..7 呼吸
      display.drawCircle(cx, cy, r, SH110X_WHITE);
      display.fillCircle(cx, cy, 2, SH110X_WHITE);
      // 两侧声波弧（手动画点：右侧 -60°~60°，左侧 120°~240°）
      for (int k = 1; k <= 2; k++) {
        int rr = 6 + k * 3;
        for (int deg = -60; deg <= 60; deg += 12) {
          float a = deg * PI / 180;
          display.drawPixel(cx + 3 + (int)(rr * cos(a)), cy + (int)(rr * sin(a)), SH110X_WHITE);
          display.drawPixel(cx + 3 + (int)(rr * cos(a + PI)), cy + (int)(rr * sin(a + PI)), SH110X_WHITE);
        }
      }
      break;
    }
    case UI_RECORD: {
      // 录音中：音量柱状条（用历史峰值画均衡器）
      int bars = 8;
      int bw = 3, gap = 2;
      int totalW = bars * (bw + gap) - gap;
      int x0 = cx - totalW / 2;
      for (int i = 0; i < bars; i++) {
        int v = uiLevels[i];
        int h = 2 + v;
        if (h > 20) h = 20;
        display.fillRect(x0 + i * (bw + gap), cy - h / 2, bw, h, SH110X_WHITE);
      }
      break;
    }
    case UI_RECOGNIZE:
    case UI_THINK: {
      // 识别/思考：旋转虚线圆弧 + 中心旋转短线
      int seg = (t / 90) % 12;
      for (int i = 0; i < 12; i++) {
        float a = i * 30 * PI / 180 - PI / 2;
        int x = cx + (int)(10 * cos(a));
        int y = cy + (int)(10 * sin(a));
        int d = (i - seg + 12) % 12;
        if (d < 4) display.fillCircle(x, y, 2, SH110X_WHITE);
        else display.drawPixel(x, y, SH110X_WHITE);
      }
      // 中心三点依次跳动
      for (int i = 0; i < 3; i++) {
        int on = ((t / 200) + i) % 3 == 0;
        display.fillCircle(cx - 6 + i * 6, cy, on ? 2 : 1, SH110X_WHITE);
      }
      break;
    }
    case UI_SPEAK: {
      // 回答中：跳动的均衡器 + 右侧声波
      int bars = 7;
      int bw = 3, gap = 2;
      int x0 = cx - (bars * (bw + gap) - gap) / 2;
      for (int i = 0; i < bars; i++) {
        int h = 4 + (int)(10 * abs(sin(t / 180.0 + i * 0.9)));
        display.fillRect(x0 + i * (bw + gap), cy - h / 2, bw, h, SH110X_WHITE);
      }
      break;
    }
    case UI_ERROR: {
      // 错误：闪烁的叉号
      if ((t / 400) % 2 == 0) {
        display.drawLine(cx - 8, cy - 8, cx + 8, cy + 8, SH110X_WHITE);
        display.drawLine(cx + 8, cy - 8, cx - 8, cy + 8, SH110X_WHITE);
      } else {
        display.drawCircle(cx, cy, 10, SH110X_WHITE);
      }
      break;
    }
  }
}

// 屏幕刷新（由独立任务调用）：把实时音量推进历史并整体重绘
void uiTick(int livePeak) {
  if (!screenOK) return;

  if (livePeak >= 0) gLivePeak = livePeak;

  // 每 ~80ms 重绘一次（约 12fps），足够流畅
  unsigned long now = millis();
  if (now - uiLastDraw < 80) return;
  uiLastDraw = now;

  // 把当前音量归一化后推进历史数组（0..24）
  int v = gLivePeak / 150;
  if (v > 24) v = 24;
  if (v < 0) v = 0;
  for (int i = 0; i < 23; i++) uiLevels[i] = uiLevels[i + 1];
  uiLevels[23] = (uint8_t)v;

  display.clearDisplay();
  drawHeader();
  drawAnimation(now);
  // 分隔线：顶部标题+动画 与 下方文字区
  display.drawLine(0, 27, SCREEN_WIDTH - 1, 27, SH110X_WHITE);
  drawTextArea();
  display.display();
}

// 独立屏幕任务：录音/网络请求阻塞主循环时，动画仍流畅运行
void uiTask(void *param) {
  while (true) {
    uiTick();
    vTaskDelay(pdMS_TO_TICKS(40));
  }
}