# esp32s3-voice-terminal

[![Build](https://github.com/ahmedjan/esp32s3-voice-terminal/actions/workflows/build.yml/badge.svg?branch=main)](https://github.com/ahmedjan/esp32s3-voice-terminal/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/ahmedjan/esp32s3-voice-terminal?label=release&color=blue)](https://github.com/ahmedjan/esp32s3-voice-terminal/releases/latest)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

**ESP32-S3 智能语音对话终端** —— 基于 Freenove ESP32-S3-WROOM（N16R8）的"哈喽"唤醒 + 云端 AI 语音对话设备。说一声"哈喽"唤醒，再说一句话，设备自动收音、识别、交给大模型思考，再用喇叭把回答念出来，全程无需按键。

- 项目主页：https://lab.ihsan.vip
- 联系邮箱：ajmai@msn.com
- 开源协议：[MIT](LICENSE) —— 欢迎提 Issue / PR 一起改进

---

## 快速开始

```bash
git clone https://github.com/ahmedjan/esp32s3-voice-terminal.git
cd esp32s3-voice-terminal
cp src/config_example.h src/config_local.h    # Windows 下手动复制并改名为 config_local.h
# 编辑 src/config_local.h，填入你自己的 WiFi 密码、百度语音与阿里云密钥
# （或先去 https://github.com/ahmedjan/esp32s3-voice-terminal 网页右上角 Code 按钮复制地址）
pio run -t upload
```

> 需要 [PlatformIO](https://platformio.org/)（VS Code 插件或 CLI）。真实密钥只放在本地 `src/config_local.h`，已被 `.gitignore` 忽略；公开仓库只有占位模板 `src/config_example.h`。烧录后打开串口（115200）即可看到 `[VAD]` / `[ASR]` / `[TTS]` 日志。

---

## 一、项目说明

### 它能做什么

按下电源后，设备自动初始化并进入**待唤醒**状态（屏幕显示"请说 哈喽 唤醒"）。用户先说唤醒词"**哈喽**"，设备识别到后播报"我在呢，有什么可以帮您"，随后进入聆听、录音；录音上传百度语音识别成文字，交给阿里通义千问（qwen-max）生成回复，最后用百度 TTS 合成语音从喇叭播放。回答较长时，中途说"哈喽"即可**打断**并直接开始下一句，不必等它念完。

**一句话链路：**

```
说"哈喽" → 唤醒播报 → 说话 → PDM 录音 → 百度 ASR → 阿里 qwen-max → 百度 TTS → NS4168 功放 → 喇叭出声
```

### 核心特性

- **唤醒词交互**：说"哈喽"（也支持 哈罗 / hello / 嗨喽 等）唤醒，播报"我在呢，有什么可以帮您"后才开始录音，避免误收音；无需按 BOOT 键
- **打断续接**：回答较长时中途再说唤醒词即可打断，并用刚捕获的话直接开始下一轮对话，不必等念完
- **长句支持**：单次最长录音 33 秒，说完停顿 3 秒自动收尾（屏幕显示 3 秒倒计时）；唤醒后 10 秒没说指令自动退回待唤醒
- **长回复连贯播放**：按完整句子切成大块（约 60 字/块），后台预取下一块；普通回答一口气念完，段间几乎无等待，句间仍可打断
- **状态可视化 + 动画**：OLED 屏幕用独立任务驱动动画，清晰区分待唤醒、唤醒播报、录音、识别、思考、回答等状态，录音时显示实时音量波形
- **PSRAM 充分利用**：录音缓冲、ASR 请求体、TTS 音频缓冲全部放 8MB PSRAM，内部 RAM 保持充裕

---

## 二、系统架构

### 分层架构

| 层级 | 组成 | 职责 |
|---|---|---|
| **硬件层** | ESP32-S3、PDM 麦克风、NS4168 功放、SH1106 OLED | 声音采集、播放、显示 |
| **驱动层** | I2S0（RX/PDM）、I2S1（TX）、I2C、Wire | 底层外设驱动 |
| **应用层** | VAD 检测、录音管理、Base64 编解码、分段逻辑、状态机 | 业务流程控制 |
| **网络层** | WiFiClientSecure（TLS）、HTTP 手工拼装、chunked 解码 | 与云服务通信 |
| **云服务层** | 百度 Token/ASR/TTS、阿里百炼 LLM | AI 能力 |

### 数据流图

```
                    ┌─────────────────────────────────────────────┐
                    │              ESP32-S3 (主控)                 │
                    │                                             │
  说话 ──► [PDM 麦克风] ──I2S0 RX──► [VAD 检测] ──► [录音到 PSRAM]   │
                    │                    │                        │
                    │                    ▼                        │
                    │           [Base64 + JSON 拼装]              │
                    │                    │                        │
                    └────────────────────┼────────────────────────┘
                                         │ HTTPS
                                         ▼
                              ┌──────────────────────┐
                              │ 百度 ASR (vop.baidu) │ ──► 文字
                              └──────────────────────┘
                                         │
                                         ▼
                              ┌──────────────────────┐
                              │ 阿里 qwen-max (LLM)  │ ──► 回复文本
                              └──────────────────────┘
                                         │
                                         ▼
                              ┌──────────────────────┐
                              │ 百度 TTS (tsn.baidu) │ ──► PCM 音频
                              └──────────────────────┘
                                         │ HTTPS 下载到 PSRAM
                                         ▼
                    ┌─────────────────────────────────────────────┐
                    │  I2S1 TX ──► NS4168 功放 ──► 喇叭播放         │
                    │  OLED 同步显示 "正在回答 / 播放中"             │
                    └─────────────────────────────────────────────┘
```

### 屏幕 UI 状态与动画

屏幕（128×64 OLED）分两段：**顶部区**（y=0..25）左侧为「语音助手」标题 + 状态灯，右侧为动画（中心 cx=98, cy=12，最大半径 10）；**下方文字区**（分隔线 y=27）主标题 y=31、副信息 y=47，行距 16px，12px 字高，底部留 5 行空白不贴屏底。动画由独立 FreeRTOS 任务 `uiTask` 以约 25fps 驱动，因此录音/网络请求阻塞主循环时动画依然流畅。

界面文字全部为中文：用 `gen_cn_font.py` 从宋体生成 **12×12 点阵字库** `src/cn_font.h`（GB2312 一级汉字 + 标点 + 代码中出现的所有汉字，共 3787 字，每字 24 字节，约 100KB 编译进 Flash）。`drawMixedText()` 负责中英文混排（ASCII 用 6×8、中文用 12×12，超宽自动截断，未收录字画空心方块）。字号选 12px 而非 11px：12px 笔画完整清晰，11px 点阵会把笔画拆散。

| 状态 | 触发时机 | 动画效果 |
|---|---|---|
| `UI_BOOT/WIFI/CALIB/TOKEN` | 开机初始化各阶段 | 旋转点阵环 + 中心方块 |
| `UI_READY` | 待唤醒 / 正在聆听 | 呼吸圆 + 两侧声波弧；文案"请说 哈喽 唤醒"或"请说话" |
| `UI_RECOGNIZE`（唤醒） | 识别唤醒词中（短录约 1.2 秒） | 旋转虚线弧 + 中心跳动三点 |
| `UI_SPEAK`（唤醒播报） | 播报"我在呢，有什么可以帮您" | 跳动的均衡器柱状条 |
| `UI_RECORD` | 检测到人声、录音中 | 实时音量柱状均衡器（随说话跳动） |
| `UI_RECOGNIZE` | 百度 ASR 识别中 | 旋转虚线弧 + 中心跳动三点 |
| `UI_THINK` | LLM 思考中 | 同上 |
| `UI_SPEAK` | TTS 播放中 | 跳动的均衡器柱状条 |
| `UI_ERROR` | 没听清/失败 | 闪烁的叉号/圆圈 |

> 相关函数：`uiSetState()` 设置状态文案、`uiTick()` 绘制、`uiTask()` 独立刷新任务。实时音量由全局变量 `gLivePeak` 在主循环和录音循环中更新，屏幕任务读取并推入 `uiLevels[24]` 历史画波形。

### 主程序状态机

会话分三态：`SESS_IDLE`（待唤醒）、`SESS_AWAKE`（已唤醒，等指令）、`SESS_BUSY`（交互中，主循环被阻塞）。

```
  ┌──────────┐  说"哈喽"  ┌──────────┐  播报提示语  ┌──────────┐
  │ SESS_IDLE│ ──短录1.2s─► │ 唤醒播报  │ ────────────► │ SESS_AWAKE│
  │ 待唤醒   │  ASR判唤醒词 │ "我在呢…" │              │ 正在聆听  │
  └────▲─────┘              └──────────┘              └────┬─────┘
       │                                                   │ 检测到人声
       │ 播报中/回答中说"哈喽"可直接打断                    ▼
       │                                            ┌──────────┐
       │                                            │  录音    │ 说完静音3秒
       │                                            │ RECORDING│ ──────┐
       │                                            └──────────┘       ▼
       │                                                          ┌──────────┐
       │                                                          │   ASR    │ 语音识别
       │                                                          └────┬─────┘
       │                                                               ▼
       │                                                          ┌──────────┐
       │                                                          │   LLM    │ 大模型思考
       │                                                          └────┬─────┘
       │                                                               ▼
       │                                                          ┌──────────┐
       │                                                          │   TTS    │ 大块播放
       │                                                          │段间可打断│
       │                                                          └────┬─────┘
       │                       10秒无指令 / 回答结束 + 1.5s 防回声冷却
       └────────────────────────── 回到待唤醒 ◄─────────────────────────┘
```

- **唤醒检测**：待唤醒时短录 ~1.2 秒走百度 ASR，含唤醒词（哈喽/哈罗/hello/嗨喽/好喽/哈喽喽）即进入唤醒态；起音校验挡掉误触发，失败保持界面不动避免闪屏。
- **播报后重新计时 10 秒**，超时未说指令自动退回待唤醒。
- **打断**：播报或 TTS 回答期间再说唤醒词，用 `bargeInListenCapture()` 捕获的语音直接续接为新指令（跳过冷却与 DMA 清理）。

---

## 三、项目结构

```
<项目根目录>/
├── platformio.ini          # PlatformIO 工程配置（板型、框架、依赖库）
├── .github/workflows/build.yml  # GitHub Actions：编译 + 合成单文件固件 + 上传产物
├── .gitignore              # Git 忽略规则（.pio / .vscode / src/config_local.h 等）
├── LICENSE                 # MIT 开源协议
├── include/                # 公共头文件目录（当前为空）
├── lib/                    # 本地库目录（当前为空）
├── test/                   # 测试目录（当前为空）
├── gen_cn_font.py          # 中文字库生成脚本（宋体 12×12 点阵 → src/cn_font.h）
├── src/
│   ├── main.cpp            # ★ 主程序（唯一参与编译）
│   ├── config_local.h      # ★ 本地私有配置（密钥，已被 .gitignore 忽略，不上传）
│   ├── config_example.h    # ★ 公开配置模板（占位符，clone 后复制成 config_local.h）
│   └── cn_font.h           # 自动生成的中文 12×12 点阵字库（勿手改）
└── .pio/                   # PlatformIO 构建产物（编译缓存、固件，已忽略）
```

**关键文件说明：**

- **`src/main.cpp`**：全部业务逻辑，包含屏幕驱动、麦克风初始化、VAD、录音、ASR、LLM、TTS、功放控制。PlatformIO 只编译这个文件。
- **`src/config_local.h`**：本地私有配置，存放 WiFi 密码和各云服务商密钥，**已被 `.gitignore` 忽略，不会上传**。
- **`src/config_example.h`**：公开配置模板，只含占位符。`main.cpp` 优先读 `config_local.h`，找不到时自动退回到本模板，保证 clone 后可直接编译。
- **`src/cn_font.h`**：中文点阵字库，由 `python gen_cn_font.py` 生成，改动界面文案后若出现新汉字需重新运行脚本。

---

## 四、硬件设备

### 主控板

| 项目 | 参数 |
|---|---|
| 型号 | Freenove ESP32-S3-WROOM（N16R8） |
| Flash | 8 MB |
| PSRAM | 8 MB（实测约 8189 KB 可用） |
| 框架 | Arduino（PlatformIO `espressif32` 平台） |
| 串口芯片 | CH343 USB 转串口，当前识别为 **COM6** |
| 波特率 | 115200 |

### 外设模块

| 设备 | 型号 | 接口 | 作用 |
|---|---|---|---|
| **麦克风** | LMD2718T | PDM 数字麦克风（单比特） | 语音采集 |
| **功放** | NS4168 | I2S 输入，D 类功放 | 驱动喇叭播放 TTS |
| **显示屏** | SH1106 OLED | I2C，128×64，地址 0x3C/0x3D | 状态显示 |
| **喇叭** | 模块自带 | 接 NS4168 输出 | 播放语音 |
| **摇杆模块**（可选） | 游戏手柄 7 向摇杆 | GND/5V/VRX/VRY/SW | 目前未接，VAD 已够用 |

> 音频模块照片确认：LMD2718T 是 PDM 数字麦，NS4168 是 I2S 输入的 D 类功放。
>
> 📘 **音频模块详细使用说明**（引脚、参数、注意事项、故障排查、代码索引）见根目录 [`音频模块使用说明.md`](./音频模块使用说明.md)。

---

## 五、引脚连接

### 引脚总表

| 功能 | 信号 | ESP32-S3 GPIO | 备注 |
|---|---|---|---|
| **PDM 麦克风** | CLK（时钟） | **GPIO 42** | PDM RX 模式下时钟走 `ws_io_num` |
| | DATA（数据） | **GPIO 41** | `data_in_num` |
| **NS4168 功放** | BCLK（位时钟） | **GPIO 4** | |
| | LRCLK（帧时钟/WS） | **GPIO 5** | |
| | SDATA / DOUT（数据） | **GPIO 17** | |
| **SH1106 OLED** | SDA（数据） | **GPIO 9** | ⚠️ 与旧备份的 8/9 相反，以本表为准 |
| | SCL（时钟） | **GPIO 8** | |
| **BOOT 按键** | — | GPIO 0 | 代码里 `INPUT_PULLUP`，但当前流程**不使用按键** |

### 引脚相关的关键实现

- **麦克风 PDM 时钟**：ESP-IDF 文档明确 PDM RX 模式下时钟走 `ws_io_num` 而非 `bck_io_num`。曾因把 CLK(42) 填到 `bck_io_num`、ws 填 `NO_CHANGE`，导致 PDM 无时钟、采样恒为 `-30935`（直流平线）。现已修正为 `bck=NO_CHANGE, ws=42, data_in=41`。
- **功放"停放"**：NS4168 模块未引出 CTRL 脚，功放常使能。`initSpeaker()` 开机不装 I2S 驱动，只把 BCLK/LRCLK/DOUT 三条线拉低，避免上电啸叫；播放时才 `speakerStart()` 装驱动。
- **播放声道**：实测（纯音自检）`I2S_CHANNEL_FMT_ONLY_LEFT` + `use_apll=false` 出声干净；`ONLY_RIGHT` 在本驱动下数据排布异常，听感是电流杂音，故弃用。
- **OLED 地址**：`initScreen()` 开机扫描 I2C 总线打印设备地址，优先用 `0x3C`，失败自动重试 `0x3D`；所有显示经 `screenOK` 标志保护，初始化失败不死机。

---

## 六、依赖与云服务

### 库依赖（`platformio.ini`）

| 库 | 版本 | 用途 |
|---|---|---|
| Adafruit SH110X | ^2.1.10 | OLED 屏幕驱动 |
| Adafruit GFX Library | ^1.11.9 | 图形/文字绘制 |
| WebSockets | ^2.7.3 | 预留，当前代码未使用 |
| ArduinoJson | ^7.2.2 | JSON 解析（V7 API） |

### 云服务接口

| 服务 | 端点 | 作用 | 关键参数 |
|---|---|---|---|
| 百度 Token | `aip.baidubce.com/oauth/2.0/token` | 获取 access_token | client_id / client_secret |
| 百度 ASR | `vop.baidu.com/server_api` | 语音转文字 | `dev_pid=1537` 普通话，空结果重试 `1737` 英语；`format=pcm`, `rate=16000` |
| 百度 TTS | `tsn.baidu.com/text2audio` | 文字转语音 | `aue=4`（原始 PCM 16k/16bit/单声道），`spd=5`, `vol=6`, `per=0`（女声） |
| 阿里百炼 LLM | `your-app-id.cn-beijing.maas.aliyuncs.com/.../chat/completions` | 对话生成 | 模型 `qwen-max`，Bearer Token 鉴权 |

> **aue 参数坑**：`aue=3` 返回的是 MP3，不能直接喂 I2S；实测 `aue=4` 才是原始 PCM-16k，`aue=5` 为 8k，`aue=6` 为带 44 字节头的 WAV。当前固定用 `aue=4`。

---

## 七、关键实现细节

### 1. VAD 自动语音检测

- 每块采样 40ms（640 采样点），`chunkPeakDev()` 先去掉约 400 的直流偏置，再算峰值偏差。
- 开机 `calibrateNoiseFloor()`：丢弃前 400ms 等麦克风稳定，采 40 块（1.6 秒），取峰值的 **75 分位数**作底噪（不能用最大值，上电冲击会把阈值顶到永不触发）。
- 触发阈值 = `max(底噪 × 4, 800)`，上限 8000。实测房间底噪 p75≈27，阈值定为 800。
- **起音校验**：触发后先看前 200ms（5 块），至少 4 块有声才算真说话；环境中约 80ms 的周期短脉冲会在 200ms 内被丢弃。
- 交互结束后有 1.5 秒冷却，并清空 5 块 DMA，防止回声/尾音连发。

### 2. 录音策略

- 最长录音 **33 秒**（缓冲 1,056,000 字节，放 PSRAM；百度单次识别上限 60 秒）。
- **说完收尾用滑动窗口**（关键修复）：每块用 `chunkVoicedCount()` 统计"超阈值采样点占比 ≥3%"才算有声（抗单点尖峰）；再用 75 块（**3 秒**）环形窗口，窗口内有声块占比 ≤25% 就判"说完了"，容许环境零星噪声穿插。连续静音判据同样设为 3 秒，两条路径取先到者。
  - 为什么是 3 秒：1 秒太短，句中自然停顿会被当成说完、把话截断（实测识别成"你。"这种半句）；但判据必须抗房间底噪（峰值常年 4000~6000），否则零星尖峰打断连续计数会一路录满 33 秒。3 秒 + 滑动窗口兼顾"不截断、不久等、不被噪声卡住"。
  - 实测：说完话约 3 秒收尾（录音 = 说话时长 + ~3 秒），识别到完整长句"测试完毕，123测试完毕"。结尾保留 300ms 尾音，屏幕实时显示 `3.0s→0` 倒计时。
- `i2s_read` 先读到内部 RAM 的小缓冲 `stage[640]`，再 `memcpy` 进 PSRAM 大缓冲——因为 S3 的 I2S DMA 直接写 PSRAM 会丢数据（曾导致每次只录到 330ms）。
- 录完裁掉尾部多余静音，只保留设定尾音长度。
- 代码中保留 `[TIMING]` 分段计时日志（录音/ASR/LLM/TTS/端到端），排查延迟时看这几行即可。

### 3. ASR 请求

- 手工拼 JSON，`base64` 数据用 `appendBase64To()` 直接写进 `char*` 缓冲，整条请求体（长句可达 400KB+）放 PSRAM，避免 ArduinoJson / String 多次拷贝导致内存峰值。
- 所有 HTTP 读取循环都有 deadline 超时保护（发送 60s / 响应 45s），不死等。
- 百度返回 `Transfer-Encoding: chunked`，统一用 `decodeChunkedBody()` 解码后再解析 JSON。

### 4. TTS 大块连续播放（减少截断感）

- 长回复不截断：`speakTextBaidu()` 先把整段回复按句子分块——单块上限 **180 字节（约 60 个汉字，10~14 秒语音）**，短句合并、长句只在句末/逗号处切，尽量让一段话一次念完。
- 一般回复（≤60 字）只合成 **1 块**，从头到尾连续播放，中间没有任何停顿。
- 多块时长回复：播放当前块的同时，后台 FreeRTOS 任务（core0，栈 12KB）提前用百度 TTS 合成下一块（`ttsPrefetchTask`），段间不再等 TLS 握手和下载；只在句间插入约 630ms 的听音窗（480ms 开麦检测打断 + 尾音/驱动切换）。
- 打断能力保留：只有块与块之间开麦检测（每块约 10 秒一次机会），单块整段回复期间不检测；被打断时通过 `gTtsAbort` 立刻取消后台预取并释放缓冲。
- 每块 PCM 缓冲按文本长度动态估算（14KB/汉字 + 64KB，上限 2.5MB，PSRAM 优先），不再固定占 3MB；失败自动同步重试一次。日志打印 `[TTS] reply=... -> N chunk(s)` / `[TTS] chunkN ready`。

### 5. 抗杂音措施（多轮调试总结）

| 措施 | 解决的问题 |
|---|---|
| `aue=4` 原始 PCM | 避免 MP3 当 PCM 播放的噪音 |
| `ONLY_LEFT` + `use_apll=false` | `ONLY_RIGHT` 模式数据错位导致的电流杂音 |
| 先整段下载到 PSRAM，再本地连续播放 | 边下边播时 TLS/WiFi 抖动导致 I2S DMA 欠载的毛刺 |
| TX DMA 从 8×64 加到 8×256（128ms） | 给任务调度留缓冲 |
| `spkWriteAll()` 循环补写 | `i2s_write` 短写导致缺样/采样错位 |
| 播放前 `i2s_stop(I2S_NUM_0)` | 麦克风 PDM 时钟（MHz 方波）耦合进功放 |
| PSRAM 数据先 memcpy 到 4KB 内部 RAM | PSRAM 缓存未命中让 CPU 停顿、DMA 断粮 |
| 播放后补 120ms 静音 + `i2s_zero_dma_buffer` | DMA 尾巴推出 + 防止播完误触发 |

---

## 八、目前进度

### ✅ 已完成并验证

- [x] PlatformIO 工程搭建，编译通过（RAM ≈17.4%，Flash ≈31.0%）
- [x] 屏幕驱动移植：I2C 扫描、0x3C/0x3D 自动探测、全流程状态显示，实测屏幕点亮
- [x] 麦克风 PDM 时钟引脚修正，采样从恒定直流变为正常波形
- [x] 喇叭上电啸叫修复（静音停放 + 按需启动功放）
- [x] 免按键交互：说"哈喽"唤醒后 VAD 自动录音，实测"测试123"识别成功
- [x] 长句识别：录音上限放宽到 33 秒 + 起音校验，实测 4.7 秒长句完整识别
- [x] 百度 Token 获取（chunked 解码修复），`[Token] Success`
- [x] ASR 语音识别（普通话 1537 + 英语 1737 重试）
- [x] 阿里 qwen-max LLM 对话
- [x] 百度 TTS 语音合成与播放，实测能听到清晰女声朗读
- [x] 杂音治理（见上表），听感已明显改善
- [x] 长回复分段播放：解决"AI 说话中途被截断"，实测长回答分多段完整念完
- [x] TTS 播放连贯性优化（2026-12-16）：改为大块（≤180 字节/块）合成 + 后台预取下一块，普通回复一块连续念完，段间不再等网络
- [x] 唤醒词"哈喽"模式：待唤醒 → 播报"我在呢，有什么可以帮您" → 聆听录音，10 秒超时退回
- [x] 播放打断续接：回答中说唤醒词即可打断并续接为新指令
- [x] 屏幕状态机 UI：待唤醒/唤醒播报/录音/识别/思考/回答动画，独立任务刷新
- [x] 说完话收尾优化：滑动窗口抗噪声，1 秒→3 秒避免截断，实测完整长句识别
- [x] 端到端分段计时日志（`[TIMING]`），便于定位"说完话多久开始处理"

### 典型实测日志

```
[Screen] I2C devices: 0x3C
[Screen] OK, address=0x3C
[OK] Mic initialized
[OK] Speaker parked (silent)
[Token] Success
[VAD] noisePeak(p75)=28, trigger threshold=800
--- [Voice Detected] ---
[DEBUG] Recorded 150400 bytes (4700 ms), peak=11321, voicedChunks=67
[ASR] Request body len=200723 (psram), free heap=278692
[ASR Result] 我感觉有点冷，你说说我应该怎么办？
[LLM Response] ...
[TTS] reply=... bytes -> N chunk(s) (max=180 bytes)
[TTS] chunk0 ready in ... ms, pcm=... bytes
[TTS] downloaded ... bytes in ... ms
[TTS] played pcm=... bytes, maxWriteBlock=128 ms
--- [Interaction End] ---
```

### 当前固件状态

- **编译烧录**：已完成，板上固件为当前最新代码，端口 COM6（CH343）。
- **链路**：百度 ASR（普通话 1537，空结果重试英语 1737）→ 阿里 qwen-max LLM → 百度 TTS 分段播放。配置见 `src/config_local.h`。
- **最新验证**：说完话约 3 秒自动收尾，识别到完整长句（如"测试完毕，123测试完毕"），不再截断也不再久等；屏幕 3 秒倒计时正常。
- **已完成验证项**：屏幕点亮、麦克风波形、功放无啸叫、"哈喽"唤醒触发、长句 33 秒录音、长回答连贯播放与打断、状态机动画 UI。
- **建议的后续听感验证**：问一个长问题（如"详细讲讲人体的血液循环"），确认 TTS 每段都念完、无中途静音。

---

## 九、可能存在的问题

### 🔴 安全隐患

1. **密钥安全**：公开仓库**不含任何真实密钥**。真实密钥只在你本地的 `src/config_local.h`（已被 `.gitignore` 忽略），公开的是 `src/config_example.h` 模板。提交前请用 `git status` 确认没有 `config_local.h`，不要使用 `git add -f src/config_local.h`。若曾经误传过密钥，请立刻到百度智能云 / 阿里云控制台重置。

### 🟡 功能待完善

2. **百度 Token 不刷新**：`tokenExpireTime` 计算了但从未使用，token 只在开机取一次。百度 token 有效期约 30 天，长期连续运行过期后 ASR/TTS 会失效。建议加过期检测与自动重取。

3. **小语种识别有限**：当前主模型是普通话（1537），空结果时重试英语（1737）。粤语、四川话等方言未支持；用户反馈某些"小语种"识别不出。可通过调整 `dev_pid` 扩展（百度还支持 1637 粤语等）。

4. **打断时机**：TTS 现在按大块（约 60 字）连续播放，单块回复期间不开麦，无法中途打断，只能在块与块之间的听音窗（约 0.6 秒）开口；块内字数越多越流畅，但可打断的窗口越少。如需更灵敏打断，可调小 `TTS_CHUNK_MAX_BYTES`（如 90 字节 ≈ 30 字）。

5. **无网络降级**：所有 AI 能力依赖云端，断网时设备无法识别/回答。目前只有屏幕/串口提示，没有本地兜底。

### 🟢 代码清理

6. **备份文件已清理**：`src/` 下早期的 `main.cpp_1`、`main.cpp_baidu_tokenok`、`main.cpp_zhongwen_baidu_ok` 三个备份已删除，现在只保留 `main.cpp`、`config_local.h`（本地私有）、`config_example.h`（公开模板）、`cn_font.h`。

7. **WebSockets 依赖未使用**：`platformio.ini` 里装了 WebSockets，但代码从未使用，是早期为流式 TTS 预留的。可以移除以减小编译体积。

8. **调试日志较多**：串口每秒打印 `[VAD] peak=...`，长时间运行日志会比较杂乱。正式发布时可降低频率。

### ⚪ 硬件相关

9. **环境短脉冲干扰**：房间里有约 80ms 的周期性短促声，靠起音校验过滤。若环境变化导致误触发，可调整 `voiceThreshold` 或起音校验的块数要求。

10. **摇杆模块未接**：用户手上有 7 向摇杆模块（GND/5V/VRX/VRY/SW），目前未接。若日后需要手动按钮，只需把 SW 与 GND 接任意空闲 GPIO（如 GPIO14，`INPUT_PULLUP`），不必接 5V。

---

## 十、编译与烧录

安装 PlatformIO（VS Code 插件或 CLI）后，在工程根目录执行：

```bash
pio run            # 编译
pio run -t upload  # 编译并烧录（板型已在 platformio.ini 配好）
pio device list    # 查看串口设备
```

本机 Windows 的 PlatformIO 不在 PATH，完整路径示例（COM6 / CH343）：

```bash
~/.platformio/penv/Scripts/platformio.exe run -t upload
```

> `platformio.exe device monitor` 在本机管道环境里不好用，调试时可用 Python + pyserial 读串口（115200）：
> ```bash
> ~/.platformio/penv/Scripts/python.exe -c "
> import serial, time
> s = serial.Serial('COM6', 115200, timeout=1)
> end = time.time() + 20
> while time.time() < end:
>     line = s.readline()
>     if line: print(line.decode('utf-8','replace').rstrip())
> s.close()
> "
> ```

### 预编译固件（GitHub Release）

每次推送到 `main` 或推送 `v*` 标签，GitHub Actions（[build.yml](.github/workflows/build.yml)）都会按 `platformio.ini` 里的 `freenove_esp32_s3_wroom` 环境编译，并把 bootloader + 分区表 + boot_app0 + 固件用 `esptool merge_bin` 合成单文件镜像（8 MB Flash / qio / 80 MHz / app 偏移 `0x10000`），作为 Actions artifact 与 Release 附件提供。

从 [最新 Release](https://github.com/ahmedjan/esp32s3-voice-terminal/releases/latest) 下载 `esp32s3-voice-terminal-full.bin` 后，一条命令烧到 `0x0`：

```bash
esptool.py --chip esp32s3 -p COM6 -b 921600 write_flash 0x0 esp32s3-voice-terminal-full.bin
```

**前置条件与限制（务必先看）：**

- 硬件必须是 **ESP32-S3 + 8 MB Flash + 8 MB PSRAM**（Freenove ESP32-S3-WROOM N8R8，或同款带 8 MB PSRAM 的 N16R8 模组），外设接线需与「五、引脚连接」一致，否则会出现黑屏、无声、采不到音等问题。
- 仓库里不含任何密钥，Release 镜像由 `src/config_example.h` 的占位配置编译而来：烧录后**能正常开机、点亮屏幕、进入"请说 哈喽 唤醒"待唤醒状态**，但 WiFi 与百度 / 阿里云接口都连不上，无法完成真实对话。
- 想真正跑通对话：把 `src/config_example.h` 复制成 `src/config_local.h` 填好自己的密钥，再执行 `pio run -t upload` 本地编译烧录（密钥只留在本机，既不会进仓库，也不会进 CI 产物）。
- Actions artifact 保留 90 天；需要长期可用的下载入口请用 Release 附件。

---

## 十一、调试速查

| 现象 | 可能原因 | 排查方法 |
|---|---|---|
| 屏幕不亮 | I2C 接线/地址错 | 看 `[Screen] I2C devices:` 扫描结果 |
| 采样恒为 -30935 | PDM 时钟引脚错 | 确认 ws=42, data_in=41 |
| 喇叭上电啸叫 | 功放未停放 | 确认 `[OK] Speaker parked (silent)` |
| ASR 返回空 | 录音太短/静音/小语种 | 看 `[DEBUG] Recorded ... ms` 和 `voicedChunks` |
| 说完话干等二十几秒 | 收尾判据失效、录满 33 秒 | 看 `[TIMING] record wall time`，正常应为"说话时长+3秒"；若 ~33000ms 说明判据被噪声卡住 |
| 话被截断成半句 | 收尾太快、句中停顿被切 | 确认 3 秒判据生效，看 `[DEBUG] ... winVoiced=x/75` 是否 ≤25%；偏早则调大 `REC_END_SILENCE_MS` |
| `[Token] Failed` | 网络/密钥错 | 检查 WiFi、本地 `src/config_local.h` 填写是否正确 |
| TTS 电流杂音 | 声道/字节对齐/DMA | 确认 `ONLY_LEFT` + `use_apll=false` |
| 说话被截断 | 文本/分块 | 看 `[TTS] reply=... -> N chunk(s)` 及各块长度是否覆盖全部回答 |
| `[HIT CAP]` | 单块音频超动态缓冲上限 | 缩短回复或调大 `ttsFetchPcm()` 里的估算上限 |

---

## 十二、参与改进

欢迎任何形式的贡献：

- **提 Issue**：说清现象、复现步骤，附上串口日志（尤其 `[TIMING]` / `[TTS]` 行）。
- **发 Pull Request**：Fork → 建分支 → 修改 → 提交 PR。改 C++ 请先在真机上跑通编译与烧录。
- **可改进的点**：VAD 收尾时长、TTS 分块大小（`TTS_CHUNK_MAX_BYTES`）、屏幕文案与动画、更多唤醒词、方言 ASR 等，都集中在 `src/main.cpp`。
- 硬件接线与参数细节见 [`音频模块使用说明.md`](音频模块使用说明.md)。

联系：https://lab.ihsan.vip　｜　ajmai@msn.com

---

*文档整理：2026-12-16　｜　基于当前 `src/main.cpp`（3 秒滑动窗口收尾 + 大块连续 TTS + 后台预取 + 状态机 UI 版本）*
