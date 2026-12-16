#ifndef CONFIG_EXAMPLE_H
#define CONFIG_EXAMPLE_H

// ============================================================================
//  配置模板 —— 公开仓库只包含这个文件，真实密钥请放在本地的 config_local.h
//
//  使用方法：
//    1. 复制本文件：  cp src/config_example.h src/config_local.h
//       （Windows 也可直接手动复制并改名为 config_local.h）
//    2. 把下面所有 YOUR_xxx / sk-xxx 占位符换成你自己的值
//    3. src/config_local.h 已被 .gitignore 忽略，不会被提交到 Git
//
//  说明：main.cpp 会优先 #include "config_local.h"（本地私有），
//        找不到时才退回本模板。仅用模板也能编译通过，但无法连接 WiFi 和云服务。
// ============================================================================

// ================= WiFi 配置 =================
#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

// ================= 阿里云百炼 LLM 配置（OpenAI 兼容模式）=================
#define LLM_API_KEY "sk-YOUR_DASHSCOPE_API_KEY"
#define LLM_API_URL "https://dashscope.aliyuncs.com/compatible-mode/v1"
#define LLM_MODEL "qwen-max"

// ================= 百度语音配置 =================
// 在 https://console.bce.baidu.com/ai/ 创建应用后获得
#define BAIDU_APP_ID "YOUR_APP_ID"
#define BAIDU_API_KEY "YOUR_API_KEY"
#define BAIDU_SECRET_KEY "YOUR_SECRET_KEY"

#endif
