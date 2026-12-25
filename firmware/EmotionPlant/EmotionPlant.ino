// =====================================================================
// EmotionPlant.ino —— 主程序：状态机编排 / 按键 / 串口 CLI / 渲染调度
// ---------------------------------------------------------------------
// 「黑白像素风 · 情绪喂养植物赛博宠物」Wio Terminal 固件入口
// 模块划分：
//   audio_sampler   麦克风 8kHz 定时采样 + 实时 RMS
//   speech_recognizer 离线 KWS（MFCC + DTW），个人教学模板
//   online_asr      可选在线 ASR 降级适配层（默认关闭）
//   sentiment       中文词典法情感判定（否定反转 + 程度副词）
//   pet_state       数值/阶段/心情/6 小时干旱衰减状态机
//   renderer        1-bit 帧缓冲、精灵/字库/气泡/粒子、脏矩形推屏
//   storage         microSD JSON 主存档 + 内部 Flash 存档页后备
//   sound           蜂鸣器非阻塞音序器
//   optional_sensors 光敏昼夜 + LIS3DH 摇一摇
// 串口命令（115200，UTF-8）：
//   help / status / save / reset / reboot / listen / teach <0..15> / teach clear
//   sim <句子> / sim advance <秒> / sim light <raw|auto> / sim shake / sim sleep / sim wake
// =====================================================================
#include "config.h"
#include "pet_state.h"
#include "sentiment.h"
#include "audio_sampler.h"
#include "speech_recognizer.h"
#include "prosody.h"
#include "online_asr.h"
#include "sound.h"
#include "optional_sensors.h"
#include "storage.h"
#include "renderer.h"
#include "apps.h"                    // 番茄钟 / 闹钟 / 软时钟 / 应用配置持久化
#include "generated/art_sprites.h"   // 仅取 ART_SPRITE_FRAMES 等常量（帧数据在 renderer.cpp 里用）

// ---------------- 应用层模式 ----------------
enum AppMode : uint8_t {
  APP_IDLE = 0,
  APP_LISTENING,
  APP_RECOGNIZING,
  APP_REACT,
  APP_UPGRADE,
  APP_SLEEP
};
enum ListenPurpose : uint8_t { LISTEN_FEED = 0, LISTEN_TEACH = 1, LISTEN_SAMPLE = 2, LISTEN_CALIB = 3 };
// 这句话的判定来源：决定气泡回显与宠物台词（词听懂了 vs 只听出语气）
enum SpeechSource : uint8_t {
  SRC_TEXT = 0,        // 串口 sim / 按键注入的文本
  SRC_WORD = 1,        // KWS 直接命中词表
  SRC_TONE_ASSIST = 2, // 语气辅助命中（歧义消解 / 阈值放宽）
  SRC_TONE_ONLY = 3    // 词没听懂，纯靠语气判断
};
enum ReactKind : uint8_t { REACT_POS = 0, REACT_NEG, REACT_NEUTRAL, REACT_UNKNOWN, REACT_NOVOICE, REACT_TEACH_OK, REACT_TEACH_FAIL };

// ---------------- 全局运行状态 ----------------
static AppMode gMode = APP_IDLE;
static uint32_t gModeStartMs = 0;
static ListenPurpose gListenPurpose = LISTEN_FEED;
static int8_t gTeachWord = -1;
static uint8_t gLastListenLevel = 0;

// ---------------- 菜单与子功能（逻辑在 apps.h，界面与按键在下面）----------------
enum AppId : uint8_t {
  APPID_FEED = 0,   // 喂养（主界面）
  APPID_MENU,       // 功能菜单
  APPID_CALIB,      // 声音校准（C 端两句平淡朗读校准 + 掉电保存）
  APPID_GUIDE,      // 新手图文引导（4 页卡片，首次开机自动弹出）
  APPID_POMO,       // 番茄钟（专注伴读 + 像素番茄成就）
  APPID_SAMPLER,    // 声音采样室
  APPID_LINEAGE     // 家谱（跨代传承）
};
static AppId gApp = APPID_FEED;
static uint8_t gMenuCursor = 0;           // 菜单光标 0..MENU_ITEM_COUNT-1
static uint8_t gMenuScroll = 0;           // 菜单滚动窗口顶行
static uint8_t gGuidePage = 0;            // 新手图文引导当前页 0..GUIDE_PAGE_COUNT-1
static bool gGuideFromBoot = false;       // true=首次开机自动进入引导，false=从菜单重看
static uint8_t gCalibStep = 0;            // 声音校准进度：0=待录第1句 1=待录第2句 2=刚完成
static ProsodyFeat gCalibSamples[CALIB_SENTENCES];  // 两句平淡语音特征缓存
static uint8_t gCalibLevel = 0;           // 校准页实时音量（0..24 格）
static bool gCalibFromGuide = false;      // 从新手引导第 4 页直接跳转过来，完成后自动回主界面
static uint32_t gPomoResetConfirmUntilMs = 0; // 专注中按 B 重置的二次确认截止时刻
static uint32_t gPomoLastBreakFxMs = 0;       // 休息期间轻柔音符粒子节拍
static int16_t gPlantBaseX = UI_PLANT_X;  // 面板打开时植物让到右侧，否则用默认位置
static uint32_t gPanelSig = 0;            // 面板内容签名（变了才重画这块）
static uint32_t gSceneNow = 0;            // 渲染节拍时间戳（场景回调里取不到 now，用它）
static bool gPanelSigValid = false;
// 采样室：最近一次「只分析不喂养」的结果
static bool gSampleHas = false;
static KwsResult gSampleKws;
static ProsodyFeat gSamplePf;
static float gSampleTone = 0.0f;
static ToneKind gSampleKind = TONE_FLAT;
static int8_t gSampleWord = 0;            // 采样室里准备教的词（0..15）
static uint8_t gSampleLevel = 0;          // 采样室实时音量（0..24 格）
// 对话退出：对话进行中连按两次 A/OK → 立刻回到待机
static bool gSimCancelHeld = false;          // 验收用：模拟「识别期间按住 C」，只对下一次识别生效

// ---- 六个「奇思妙想」+ 植物语学舌回话的运行状态 ----
static bool gEchoAlways = true;              // 学舌回话开关（从 Flash 恢复，默认开启）
static bool gEchoPending = false;            // 这一轮已经哼过植物语学舌（applyEmotion 里不再叠反应音效）
static bool gMimicTalking = false;           // 正在用植物语学舌回话（驱动实时张嘴/点头嘴型同步）
static uint8_t gMimicStyle = 0;              // 0=开心/普通张嘴 1=疑问歪头 2=吓一跳 3=轻柔低落
static bool gLastWasQuestion = false;        // 上一句话尾音明显上扬（疑问句语调）
static uint8_t gMimicLineIdx = 0;            // 学舌台词轮换下标
static bool gEcoMode = false;                // 生态缸待机中
static uint32_t gLastInteractMs = 0;         // 上次任何互动时刻（生态缸计时用）
static uint32_t gEcoEnterMs = 0;             // 进入生态缸的时刻
static uint32_t gSnailStartMs = 0;           // 本轮蜗牛出发时刻
static int16_t gSnailX = -99;                // 蜗牛当前 x（-99 = 不在画面里）
static uint8_t gLoveStreak = 0;              // 连续说「喜欢你」的次数（隐藏咒语）
static bool gGreeted = false;                // 首次问候咒语是否已用掉
static uint32_t gHushUntilMs = 0;            // 「安静」咒语：屏息到什么时候
static ToneKind gLastToneKind = TONE_FLAT;   // 上一句话的语气（花园花色用）
static bool gLookOverride = false;           // 串口 look 覆盖调色板（验收用）
static float gLookOvSat = 1.0f, gLookOvWarm = 0.0f, gLookOvDim = 0.0f;
static uint8_t gLineageCursor = 0;           // 家谱面板光标（0 = 最近一代）
static uint32_t gLineageHoldMs = 0;          // 家谱面板长按 B 的起始时刻（0 = 没按着）
static bool gInheritPending = false;         // 开机后还没复述过上一代的记忆
static uint8_t gVirtualKey = 0;           // 串口 `sim key <a|b|c|ok|up|down|left|right>` 注入的虚拟按键
// 菜单项名称（顺序 = 光标顺序；第 5/6 项按运行态动态显示「学舌:开/关」「声音:开/关」）
static const char *MENU_NAMES[MENU_ITEM_COUNT] = {
  "喂养", "番茄钟", "摆件模式", "声音校准", "教它认词", "学舌:开", "声音:开", "新手引导", "家谱"
};
static bool gBubbleCaretBob = false;       // 气泡右下角小三角动画相位
static int16_t gLastTailX = -99;           // 气泡小尾巴上一次绘制位置（追踪植物移动用）

// 语气（韵律）识别运行态
static ProsodyFeat gLastProsody;      // 最近一次录音的韵律特征
static float gLastTone = 0.0f;        // 最近一次语气分
static bool gProsodyHas = false;      // 是否已经分析过至少一次
static bool gProsodyHadBaseline = false;  // 本句分析前是否已有个人基线（首句只做校准，不喂养）
static bool gAutoDump = false;            // dumpmic auto：每次录音后自动把 PCM 以十六进制导出（调试用，会卡几秒）

// 气泡状态
static char gBubbleText[112];
static uint32_t gBubbleStartMs = 0;
static uint16_t gBubbleCharMs = 0;  // 0 = 立即整句显示；>0 = 打字机每字毫秒

// 反应/升级阶段
static ReactKind gReactKind = REACT_NEUTRAL;
static char gUserLine[80];
static char gPetLine[112];
static char gUpgradePetLine[112];
static uint32_t gReactDurationMs = REACT_DURATION_MS;
static uint32_t gReactPhase2Ms = 0;
static bool gReactShowingPet = false;
static uint8_t gUpgradeStage = 0;

// 定时/调度
static uint32_t gLastRenderMs = 0;
static uint32_t gLastLogMs = 0;
static uint32_t gLastNeglectMs = 0;
static uint32_t gNextIdleBubbleMs = 0;
static uint8_t gIdleBubbleIdx = 0;
static uint32_t gDarkSinceMs = 0;
static uint32_t gBrightSinceMs = 0;
static uint32_t gLastZzzMs = 0;
static uint32_t gLastLeafMs = 0;
static uint32_t gLastShakeBonusMs = 0;
static uint16_t gLastSavedDecayTicks = 0;
static uint8_t gPrevDroop = 0;

// ---------------- 昼夜世界 / 渲染姿态（由 appRender 计算，场景回调按块绘制时读取）----------------
static uint8_t gWorldOverride = 0;    // 0 自动（跟随光敏） 1 强制白天 2 强制夜晚
static uint32_t gLastModeSwitchMs = 0; // 上次昼夜模式切换时刻（最短停留用）
static bool gWorldNight = false;       // 当前目标模式（true = 夜晚 1-bit）
static bool gLowBlink = false;         // 夜晚低电量闪烁相位
static uint8_t gPlantStage = 0;
static uint8_t gPlantFrame = 0;
static int16_t gPlantOffX = 0;
static int16_t gPlantOffY = 0;
static int16_t gBubbleReveal = -1;     // 气泡已显示字符数（-1 = 全部）
static uint8_t gGrowthCells = 0;       // 阶段内进度格（0..5）
static MoodState gMoodState = MOOD_NORMAL;
static uint32_t gHudSig = 0;           // 顶栏胶囊内容签名
static bool gHudSigValid = false;
static uint32_t gTagSig = 0;           // 第二行标签内容签名
static bool gTagSigValid = false;
static uint8_t gMeterLevel = 0xFF;     // 上次绘制的音量条电平
static uint32_t gBubbleTextSig = 0;    // 气泡文本签名
static bool gBubbleSigValid = false;
static int16_t gBubbleLastReveal = -1; // 上次已绘制的字符数
static void appDrawScene();
static void applyMoodLook(uint32_t now);
static bool playToneEcho();
static bool playMimicReply(const ProsodyFeat &pf, ToneKind kind);
static bool castSpell(const char *text, uint32_t now);
static void drawGarden();
static void drawSnail(int16_t x, int16_t y);
static void noteInteract(uint32_t now);
static void ecoUpdate(uint32_t now);
static void archiveCurrentPlant(bool dryRun, uint32_t now);
static void panelLineage(uint32_t now);
static uint8_t flowerColorFor(ToneKind k);
static const char *appName(AppId a);
static uint32_t sigMix(uint32_t h, uint32_t v);
static void panelDraw(uint32_t now);
static void appSetApp(AppId app, uint32_t now);
static void appHandleApps(uint32_t now);
static void appHandleKeys(bool confirm, bool keyB, bool keyC,
                          bool up, bool down, bool left, bool right, uint32_t now);
static bool talkInProgress();
static void handleTalkKey(uint32_t now);
static void abortConversation(uint32_t now);

// ---------------- 体感交互：物理 / 表情 / 台词 ----------------
// 弹簧阻尼摆动：gSwayPos = 植物顶端相对盆口的水平位移（逻辑像素），由倾斜量驱动
static float gSwayPos = 0.0f, gSwayVel = 0.0f;
// 竖直弹跳：gBounceY = 额外竖直偏移（负=向上），落地后带衰减反弹
static float gBounceY = 0.0f, gBounceVy = 0.0f;
// 失重上浮：举高时平滑飘到 -LIFT_FLOAT_PX，落下时由弹跳接住
static float gFloatY = 0.0f;
static uint32_t gPhysLastMs = 0;
static int8_t gPlantShear = 0;       // 实际用于绘制的剪切量（取整后）
static bool gPlantRot180 = false;    // 整株倒立绘制（设备被翻面）
static int8_t gParallaxX = 0;        // 天空视差（云/蝴蝶/星星/萤火虫）
// 表情帧（对应 generated/art_sprites.h 的帧序）：8 眩晕 9 咯咯笑 10 惊讶 11 害羞
static const uint8_t FRAME_DIZZY = 8, FRAME_GIGGLE = 9, FRAME_SURPRISE = 10, FRAME_SHY = 11;
static uint8_t gExprFrame = 0;       // 0 = 不覆盖正常选帧
static uint32_t gExprUntilMs = 0;    // 表情保持到什么时候
static uint32_t gLastPetBonusMs = 0; // 上次抚摸奖励时刻
static uint32_t gLastTapBonusMs = 0; // 上次双击奖励时刻
static bool gWasWeightless = false;  // 上一拍是否失重（用于检测落地）
static uint8_t gGestureIdx = 0;      // 台词轮换下标
// 角色整体（花盆+植物）的「重力」物理：倾斜把它拽向低的一侧，冲过头就撞屏幕边框
static float gBodyX = 0.0f, gBodyVx = 0.0f;      // 整体水平位移（逻辑像素）与速度
static float gBodyDeg = 0.0f, gBodyW = 0.0f;     // 整体倾角（度，正=顺时针）与角速度
static int16_t gBodyXInt = 0;                    // 取整后的位移（绘制/脏区用）
static int16_t gBodyDegInt = 0;                  // 取整后的倾角
static bool gSpinning = false;                   // 画圈旋风：整株正在转
static uint32_t gSpinStartMs = 0;                // 旋风起始时刻
static float gSpinDeg = 0.0f;                    // 旋风当前附加角度（0..360）
static uint32_t gLastSpinBonusMs = 0;            // 画圈心情奖励冷却
static uint32_t gLastRockBonusMs = 0;            // 摇篮心情奖励冷却
static uint32_t gLastBonkMs = 0;                 // 上次撞边框动画时刻
static uint8_t gBonkCount = 0;                   // 累计撞击次数（调试用）
static float TILT_SWAY_SIGN_RUNTIME = TILT_SWAY_SIGN;   // 摆动方向（可在串口 sim tiltinv 翻转）
// 台词库：只能用 generated/zh_font.h 里的 158 个字（tools/art_preview.py 会校验）
static const char *TAP_LINES[]    = {"别闹我呀", "我在这儿呢", "呀!"};
static const char *DTAP_LINES[]   = {"好开心!", "太棒了!", "喜欢你!"};
static const char *PET_LINES[]    = {"再摸摸我", "好喜欢你", "摸摸头"};
static const char *DIZZY_LINES[]  = {"头都大了", "别闹啦"};
static const char *SPIN_LINES[]   = {"转圈圈~", "好晕呀~", "呼呼~"};      // 画圈
static const char *ROCK_LINES[]   = {"摇呀摇…", "好舒服…", "要睡了…"};    // 摇篮
static const char *TRIPLE_LINES[] = {"别敲啦!", "晕了晕了", "咚咚咚!"};   // 三连击
static const char *FLIP_LINES[]   = {"好酷!", "啊!"};
static const char *UNFLIP_LINES[] = {"好啦", "乖了"};
static const char *LIFT_LINES[]   = {"我漂了!", "太酷了!"};
static const char *LAND_LINES[]   = {"好啦", "我在这儿呢"};
static const char *BONK_LINES[]   = {"别闹啦", "呀!", "头都大了"};

// 串口命令行缓冲
static char gCliBuf[192];
static uint8_t gCliLen = 0;

// 按键边沿检测状态
struct ButtonState {
  uint8_t pin;
  uint8_t stable;      // 已确认电平
  uint8_t lastRaw;     // 上一次原始读数
  uint32_t lastChangeMs;
  bool initialized;
};
static ButtonState gBtnA = {PIN_KEY_A, HIGH, HIGH, 0, false};
static ButtonState gBtnB = {PIN_KEY_B, HIGH, HIGH, 0, false};
static ButtonState gBtnC = {PIN_KEY_C, HIGH, HIGH, 0, false};
static ButtonState gBtnOk = {PIN_5S_PRESS, HIGH, HIGH, 0, false};
static ButtonState gBtnUp = {PIN_5S_UP, HIGH, HIGH, 0, false};
static ButtonState gBtnDown = {PIN_5S_DOWN, HIGH, HIGH, 0, false};
static ButtonState gBtnLeft = {PIN_5S_LEFT, HIGH, HIGH, 0, false};
static ButtonState gBtnRight = {PIN_5S_RIGHT, HIGH, HIGH, 0, false};

// ---------------- 前向声明 ----------------
static void appRender(uint32_t now);
static void logStatus(const char *tag);
static void logKws(const KwsResult &r);
static void logProsody(const ProsodyFeat &f, float tone, ToneKind kind);
static void dumpPcmHex(uint32_t samples);
static void logEmo(const char *src, const char *word, float wordScore, float tone, float fused);
static void applyEmotion(const char *displayText, float score, SpeechSource src, ToneKind kind, uint32_t now);
static void handleSpeech(const KwsResult &res, const ProsodyFeat &pf, float tone, ToneKind kind, uint32_t now);
static uint8_t decideWordWithTone(const KwsResult &res, float tone, bool &relaxed, bool &ambig);
static void logSent(const char *text, const SentimentResult &sr);
static void logFeed(const FeedOutcome &o, const char *reason);
static void saveNow(const char *tag);
static void bubbleSet(const char *text, uint32_t now, uint16_t charMs);
static void bubbleSetFmt(uint32_t now, uint16_t charMs, const char *fmt, ...);
static void startListening(ListenPurpose purpose, uint32_t now);
static void stopListeningAndProcess(uint32_t now);
static void processUserSentence(const char *text, bool fromKws, uint32_t now);
static void injectSentence(const char *text, uint32_t now);
static void enterReact(ReactKind kind, const char *userLine, const char *petLine, uint32_t durationMs, uint32_t now);
static void enterUpgrade(const FeedOutcome &o, const char *userLine, uint32_t now);
static void enterSleep(uint32_t now);
static void wakeUp(uint32_t now, bool sayMorning);
static void appShake(uint32_t now, bool forced);
static void appTap(uint32_t now, bool doubleTap, bool forced);
static void appPet(uint32_t now, bool forced);
static void appFlip(uint32_t now, bool flipped, bool forced);
static void appLift(uint32_t now, bool forced);
static void appLand(uint32_t now);
static void appBonk(int8_t dir, float speed, uint32_t now);
static void appHardShake(uint32_t now, bool forced);
static void appSpin(uint32_t now, bool forced);        // 画圈 → 旋风转圈
static void appRock(uint32_t now, bool forced);        // 摇篮 → 哄睡
static void appTripleTap(uint32_t now, bool forced);   // 三连击 → 晕
static void physicsUpdate(uint32_t now);
static void exprSet(uint8_t frame, uint32_t ms, uint32_t now);
static const char *pickLine(const char *const *lines, uint8_t n);
static void appFastForward(uint32_t seconds, uint32_t now);
static void processCliLine(char *line, uint32_t now);
static void doReset(uint32_t now);

// =====================================================================
// 小工具：UTF-8 安全拷贝 / 气泡设置 / 模式名
// =====================================================================
// 按完整 UTF-8 字符拷贝，避免截断半个汉字导致乱码
static void copyUtf8(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  dst[0] = 0;
  if (!src) return;
  size_t di = 0;
  int si = 0;
  while (src[si]) {
    uint8_t c = (uint8_t)src[si];
    int cl = 1;
    if ((c & 0xE0) == 0xC0) cl = 2;
    else if ((c & 0xF0) == 0xE0) cl = 3;
    else if ((c & 0xF8) == 0xF0) cl = 4;
    // 防止越界读取不完整的多字节序列
    for (int k = 1; k < cl; k++) {
      if (!src[si + k]) { cl = 1; break; }
    }
    if (di + (size_t)cl >= cap) break;  // 放不下完整字符就截断
    for (int k = 0; k < cl; k++) dst[di++] = src[si + k];
    si += cl;
  }
  dst[di] = 0;
}

static void bubbleSet(const char *text, uint32_t now, uint16_t charMs) {
  copyUtf8(gBubbleText, sizeof(gBubbleText), text);
  gBubbleStartMs = now;
  gBubbleCharMs = charMs;
}

// 变参气泡格式化（用 vsnprintf，避免 String 堆分配）
static void bubbleSetFmt(uint32_t now, uint16_t charMs, const char *fmt, ...) {
  char tmp[128];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  bubbleSet(tmp, now, charMs);
}

static const char *modeName(AppMode m) {
  switch (m) {
    case APP_IDLE: return "IDLE";
    case APP_LISTENING: return "LISTENING";
    case APP_RECOGNIZING: return "RECOGNIZING";
    case APP_REACT: return "REACT";
    case APP_UPGRADE: return "UPGRADE";
    case APP_SLEEP: return "SLEEP";
    default: return "?";
  }
}

static const char *reactName(ReactKind k) {
  switch (k) {
    case REACT_POS: return "POS";
    case REACT_NEG: return "NEG";
    case REACT_NEUTRAL: return "NEUTRAL";
    case REACT_UNKNOWN: return "UNKNOWN";
    case REACT_NOVOICE: return "NOVOICE";
    case REACT_TEACH_OK: return "TEACH_OK";
    case REACT_TEACH_FAIL: return "TEACH_FAIL";
    default: return "?";
  }
}

static const char *kwsStatusName(KwsStatus s) {
  switch (s) {
    case KWS_OK: return "OK";
    case KWS_UNKNOWN: return "UNKNOWN";
    case KWS_NO_VOICE: return "NO_VOICE";
    case KWS_TOO_SHORT: return "TOO_SHORT";
    default: return "ERROR";
  }
}

// =====================================================================
// 非阻塞调试开关：只有主机打开串口（DTR 拉高）时才输出日志
// ---------------------------------------------------------------------
// SAMD 核心的 USB Serial 在主机不读取时，每个 64 字节包最多阻塞 70ms；
// 逐字符打印一行 [STATUS] 会卡住主循环数十秒（真机踩坑）。
// 因此所有 DEBUG_LOG 日志先查 debugOn()：没人看串口就静默丢弃，主循环不阻塞。
// =====================================================================
static inline bool debugOn() {
#if DEBUG_LOG
  return Serial.dtr();  // 主机打开端口并拉高 DTR 才为 true
#else
  return false;
#endif
}

// =====================================================================
// 串口调试日志（全部带稳定前缀，方便脚本抓取）
// =====================================================================
static void logStatus(const char *tag) {
  const PetStats &s = petGetStats();
  Serial.print(F("[STATUS:")); Serial.print(tag); Serial.print(F("] mode=")); Serial.print(modeName(gMode));
  Serial.print(F(" stage=")); Serial.print(s.stage); Serial.print(F("(")); Serial.print(petStageName(s.stage)); Serial.print(F(")"));
  Serial.print(F(" growth=")); Serial.print(s.growth);
  Serial.print(F(" water=")); Serial.print(s.water);
  Serial.print(F(" mood=")); Serial.print(s.mood);
  Serial.print(F(" moodState=")); Serial.print(petMoodName(petMoodState(millis())));
  Serial.print(F(" droop=")); Serial.print(petDroopLevel(millis()));
  Serial.print(F(" sleeping=")); Serial.print(petIsSleeping() ? 1 : 0);
  Serial.print(F(" neglectMs=")); Serial.print(s.neglectMs);
  Serial.print(F(" decayTicks=")); Serial.print(s.decayTicks);
  Serial.print(F(" pos=")); Serial.print(s.positives);
  Serial.print(F(" neg=")); Serial.print(s.negatives);
  Serial.print(F(" sdDet=")); Serial.print(storageSdDetected() ? 1 : 0);
  Serial.print(F(" sdReady=")); Serial.print(storageSdReady() ? 1 : 0);
  Serial.print(F(" src=")); Serial.print(storageSourceName());
  Serial.print(F(" kwsTpl=")); Serial.print(kwsBuiltinTemplateCount());
  Serial.print(F(" userTpl=")); Serial.print(kwsUserTemplateCount());
  Serial.print(F(" light=")); Serial.print(sensorsLightRaw());
  Serial.print(F(" fps=")); Serial.print(rendererFps(), 1);
  Serial.print(F(" commitUs=")); Serial.print(rendererLastCommitUs());
  Serial.print(F(" composeUs=")); Serial.print(rendererLastComposeUs());
  Serial.print(F(" sceneUs=")); Serial.print(rendererLastSceneUs());
  Serial.print(F(" tiles=")); Serial.print(rendererLastTiles());
  Serial.print(F(" maxCommitUs=")); Serial.print(rendererMaxCommitUs());
  // 角色整体的位移/倾角（验证死区与撞边框时最直观）
  Serial.print(F(" bodyX=")); Serial.print(gBodyX, 1);
  Serial.print(F(" bodyDeg=")); Serial.print(gBodyDeg, 1);
  Serial.print(F(" tiltX=")); Serial.println(sensorsTiltX(), 2);
  Serial.print(F(" pushUs=")); Serial.println(rendererLastPushUs());
}

static void logSave(uint8_t mask, const char *tag) {
  if (!debugOn()) return;
  const PetStats &s = petGetStats();
  Serial.print(F("[SAVE] tag=")); Serial.print(tag);
  Serial.print(F(" flash=")); Serial.print((mask & 1) ? 1 : 0);
  Serial.print(F(" sd=")); Serial.print((mask & 2) ? 1 : 0);
  Serial.print(F(" stage=")); Serial.print(s.stage);
  Serial.print(F(" growth=")); Serial.print(s.growth);
  Serial.print(F(" water=")); Serial.print(s.water);
  Serial.print(F(" mood=")); Serial.print(s.mood);
  Serial.print(F(" ticks=")); Serial.println(s.decayTicks);
}

static void saveNow(const char *tag) {
  uint8_t mask = storageSave(petGetStats());
  gLastSavedDecayTicks = petGetStats().decayTicks;
  logSave(mask, tag);
}

static void logSent(const char *text, const SentimentResult &sr) {
  if (!debugOn()) return;
  Serial.print(F("[SENT] text=\"")); Serial.print(text); Serial.print(F("\" score="));
  Serial.print(sr.score, 3);
  Serial.print(F(" hits=")); Serial.print(sr.hits);
  Serial.print(F(" pos=")); Serial.print(sr.posHits);
  Serial.print(F(" neg=")); Serial.print(sr.negHits);
  Serial.print(F(" negations=")); Serial.print(sr.negations);
  Serial.print(F(" degrees=")); Serial.print(sr.degrees);
  Serial.print(F(" hit=")); Serial.println(sr.firstHit);
}

static void logFeed(const FeedOutcome &o, const char *reason) {
  if (!debugOn()) return;
  const PetStats &s = petGetStats();
  Serial.print(F("[FEED] reason=")); Serial.print(reason);
  Serial.print(F(" result="));
  if (o.judgment > 0) Serial.print(F("POSITIVE"));
  else if (o.judgment < 0) Serial.print(F("NEGATIVE"));
  else Serial.print(F("NEUTRAL"));
  Serial.print(F(" score=")); Serial.print(o.score, 3);
  // 直接用返回值里记录的“变化前数值”，避免封顶时反推失真
  Serial.print(F(" water=")); Serial.print(o.oldWater); Serial.print(F("->")); Serial.print(s.water);
  Serial.print(F("(")); Serial.print((int)o.waterDelta); Serial.print(F(")"));
  Serial.print(F(" mood=")); Serial.print(o.oldMood); Serial.print(F("->")); Serial.print(s.mood);
  Serial.print(F("(")); Serial.print((int)o.moodDelta); Serial.print(F(")"));
  Serial.print(F(" growth=")); Serial.print(o.oldGrowth); Serial.print(F("->")); Serial.print(s.growth);
  Serial.print(F(" stage=")); Serial.print(o.oldStage); Serial.print(F("->")); Serial.print(o.newStage);
  Serial.print(F(" upgraded=")); Serial.print(o.upgraded ? 1 : 0);
  Serial.print(F(" droop=")); Serial.print(o.droopBefore); Serial.print(F("->")); Serial.println(o.droopAfter);
}

static void logKws(const KwsResult &r) {
  if (!debugOn()) return;
  Serial.print(F("[KWS] status=")); Serial.print(kwsStatusName(r.status));
  Serial.print(F(" recMs=")); Serial.print((uint32_t)r.recSamples * 1000UL / MIC_SAMPLE_RATE);
  Serial.print(F(" inFrames=")); Serial.print(r.inFrames);
  Serial.print(F(" active=")); Serial.print(r.activeFrames);
  Serial.print(F(" noise=")); Serial.print(r.noiseFloor, 1);
  Serial.print(F(" gate=")); Serial.print(r.gate, 1);
  Serial.print(F(" mfcc_ms=")); Serial.print(r.mfccUs / 1000.0f, 2);
  Serial.print(F(" dtw_ms=")); Serial.print(r.dtwUs / 1000.0f, 2);
  Serial.print(F(" total_ms=")); Serial.print(r.totalUs / 1000.0f, 2);
  Serial.print(F(" peakRms=")); Serial.print(r.peakRms, 0);
  // 前 3 候选：即使 UNKNOWN 也能看出「最像哪个词、离阈值差多少」
  Serial.print(F(" top3="));
  for (uint8_t k = 0; k < 3; k++) {
    if (r.top3Word[k] == 0xFF) break;
    if (k) Serial.print(F(","));
    Serial.print(kwsWordText(r.top3Word[k])); Serial.print(F(":")); Serial.print(r.top3Dist[k], 1);
  }
  if (r.status == KWS_OK || r.status == KWS_UNKNOWN) {
    if (r.status == KWS_OK) {
      Serial.print(F(" word=")); Serial.print(r.text);
      Serial.print(F(" id=")); Serial.print(r.wordId);
      Serial.print(F(" user=")); Serial.print(r.fromUserTpl ? 1 : 0);
    } else if (r.nearWordId < kwsWordCount()) {
      // UNKNOWN 仅提示“最近词”供调参排查，不会进入情感判定/喂养
      Serial.print(F(" near=")); Serial.print(kwsWordText(r.nearWordId));
      Serial.print(F(" nearId=")); Serial.print(r.nearWordId);
    }
    Serial.print(F(" dist=")); Serial.print(r.bestDist, 2);
    Serial.print(F(" second=")); Serial.print(r.secondDist, 2);
    Serial.print(F(" margin=")); Serial.print(r.margin, 2);
  }
  Serial.println();
}

// 把最近一次录音以十六进制导出（每行 32 个样本），供 tools/prosody_lab.py --pcm 离线标定。
// 19200 样本 ≈ 77KB 文本，115200 波特率下要 6~7 秒，期间主循环阻塞——仅调试用。
static void dumpPcmHex(uint32_t samples) {
  if (samples > MIC_MAX_SAMPLES) samples = MIC_MAX_SAMPLES;
  Serial.print(F("[DUMP] samples=")); Serial.println(samples);
  for (uint32_t i = 0; i < samples; i += 32) {
    Serial.print(F("PCM "));
    for (uint32_t j = i; j < i + 32 && j < samples; j++) {
      char b[5];
      snprintf(b, sizeof(b), "%04X", (uint16_t)gMicBuf[j]);
      Serial.print(b);
    }
    Serial.println();
  }
  Serial.println(F("[DUMP] end"));
}

// =====================================================================
// 语气（韵律）识别：日志 / 词与语气的融合判定
// =====================================================================
static const char *toneKindName(ToneKind k) {
  switch (k) {
    case TONE_UP:    return "UP";
    case TONE_SHOUT: return "SHOUT";
    case TONE_SAD:   return "SAD";
    case TONE_NEG:   return "NEG";
    default:         return "FLAT";
  }
}

static void logProsody(const ProsodyFeat &f, float tone, ToneKind kind) {
  if (!debugOn()) return;
  float bF0, bVar, bRate, bLoud;
  prosodyGetBaseline(bF0, bVar, bRate, bLoud);
  Serial.print(F("[PROS] valid=")); Serial.print(f.valid ? 1 : 0);
  Serial.print(F(" f0=")); Serial.print(f.f0Mean, 1);
  Serial.print(F(" var=")); Serial.print(f.f0Range, 2);
  Serial.print(F(" rate=")); Serial.print(f.rate, 2);
  Serial.print(F(" loud=")); Serial.print(f.rmsMean, 0);
  Serial.print(F(" pause=")); Serial.print(f.pauseRatio, 2);
  Serial.print(F(" syl=")); Serial.print(f.syllables);
  Serial.print(F(" voiced=")); Serial.print(f.voiced);
  Serial.print(F(" clip=")); Serial.print(f.clipRatio * 100.0f, 1); Serial.print('%');
  if (f.clipped) Serial.print('!');
  Serial.print(F(" | base f0=")); Serial.print(bF0, 1);
  Serial.print(F(" var=")); Serial.print(bVar, 2);
  Serial.print(F(" rate=")); Serial.print(bRate, 2);
  Serial.print(F(" loud=")); Serial.print(bLoud, 0);
  Serial.print(F(" n=")); Serial.print(prosodyBaselineCount());
  Serial.print(F(" | tone=")); Serial.print(tone, 2);
  Serial.print(F(" kind=")); Serial.println(toneKindName(kind));
}

static void logEmo(const char *src, const char *word, float wordScore, float tone, float fused) {
  if (!debugOn()) return;
  Serial.print(F("[EMO] src=")); Serial.print(src);
  Serial.print(F(" word=")); Serial.print(word);
  Serial.print(F(" wordScore=")); Serial.print(wordScore, 2);
  Serial.print(F(" tone=")); Serial.print(tone, 2);
  Serial.print(F(" fused=")); Serial.println(fused, 2);
}

// 语气辅助判定：KWS 的距离分布对真人语音是「平」的，且内置 TTS 的负面词（笨蛋/坏蛋）
// 存在 DTW 枢纽偏置（普通平淡人声很容易落到 31~35）。因此对正/负面采用不对称安全门：
//   ① 歧义消解：top1/top2 距离接近且极性相反 → 正向需 tone ≥ PROSODY_MIN_TONE，负向需 tone ≤ -PROSODY_NEG_MIN_TONE
//   ② 阈值放宽：仅对正向词生效（绝不把 UNKNOWN 强行放宽成骂人的负面词）
//   ③ TTS 负面词护栏：未教学的内置 TTS 负面词在平淡/正向语气下，需同时满足更严的距离与间距门槛，
//      避免平淡说话被冤枉成「笨蛋/坏蛋」导致心情暴跌
// 返回最终采用的词 id；0xFF 表示没有可用的词
static uint8_t decideWordWithTone(const KwsResult &res, float tone, bool &relaxed, bool &ambig) {
  relaxed = false;
  ambig = false;
  // 只有 KWS 真正跑出候选词（OK 或 UNKNOWN）才参与语气辅助；静音/过短早退直接拒绝，防止误读词表第 0 词
  if (res.status != KWS_OK && res.status != KWS_UNKNOWN) return 0xFF;
  if (res.top3Word[0] == 0xFF) return 0xFF;
  uint8_t w1 = res.top3Word[0];
  uint8_t w2 = res.top3Word[1];
  float d1 = res.top3Dist[0];
  float d2 = res.top3Dist[1];
  bool tonePos = tone >= PROSODY_MIN_TONE;
  bool toneNeg = tone <= -PROSODY_NEG_MIN_TONE;

  // ① 歧义消解（正负相反时，只有语气明确偏正/偏负才由语气拍板；平淡语气绝不偏向负面词）
  if (w2 != 0xFF && (d2 - d1) < PROSODY_AMBIG_GAP) {
    SentimentResult s1, s2;
    sentimentAnalyze(kwsWordText(w1), s1);
    sentimentAnalyze(kwsWordText(w2), s2);
    bool opposite = (s1.score > SENTIMENT_THRESHOLD && s2.score < -SENTIMENT_THRESHOLD) ||
                    (s1.score < -SENTIMENT_THRESHOLD && s2.score > SENTIMENT_THRESHOLD);
    if (opposite) {
      ambig = true;
      if (tonePos) return (s1.score > 0.0f) ? w1 : w2;
      if (toneNeg) return (s1.score < 0.0f) ? w1 : w2;
      // 语气平淡且 KWS 本身也分不清正负：宁可不猜，交回中性/未知处理
      return 0xFF;
    }
  }

  // ② 阈值放宽：仅对正向词生效（语气明确开心 + 距离略超阈值）；绝不把 UNKNOWN 放宽成负面词
  if (res.status != KWS_OK && tonePos && d1 <= KWS_ACCEPT_DIST + PROSODY_RELAX_DIST) {
    SentimentResult s1;
    sentimentAnalyze(kwsWordText(w1), s1);
    if (s1.score > SENTIMENT_THRESHOLD) {
      relaxed = true;
      return w1;
    }
  }

  // ③ KWS 直接命中时，对「未教学的内置 TTS 负面词」加安全护栏
  if (res.status == KWS_OK) {
    SentimentResult sr;
    sentimentAnalyze(kwsWordText(res.wordId), sr);
    if (sr.score < -SENTIMENT_THRESHOLD && !res.fromUserTpl && !toneNeg) {
      // 平淡/正向语气 + 非个人声纹命中负面词：除非声学匹配非常确凿，否则视为 TTS 误命中并拒收
      if (res.bestDist > KWS_NEG_TTS_MAX_DIST || res.margin < KWS_NEG_TTS_MIN_MARGIN) {
        if (debugOn()) {
          Serial.print(F("[KWS] guard reject TTS neg word=")); Serial.print(res.text);
          Serial.print(F(" dist=")); Serial.print(res.bestDist, 2);
          Serial.print(F(" margin=")); Serial.print(res.margin, 2);
          Serial.print(F(" tone=")); Serial.println(tone, 2);
        }
        return 0xFF;
      }
    }
    return res.wordId;
  }

  return 0xFF;
}

// 一句话的完整判定：词 → 语气辅助 → 纯语气 → 平淡学舌 → 没听清
static void handleSpeech(const KwsResult &res, const ProsodyFeat &pf, float tone, ToneKind kind, uint32_t now) {
  gLastWasQuestion = false;
  // ---- ① 有词可用：词级情感分 × 权重 + 语气分 × 权重 ----
  bool relaxed = false, ambig = false;
  uint8_t wid = decideWordWithTone(res, tone, relaxed, ambig);
  // 植物语学舌回话：只要人声有效且开启了学舌（或未听懂词时的默认回声），先模仿你的语调+语速+句长回话
  if (pf.valid && !pf.clipped && (gEchoAlways || wid == 0xFF)) {
    playMimicReply(pf, kind);
  }
  if (wid != 0xFF) {
    const char *word = kwsWordText(wid);
    SentimentResult sr;
    sentimentAnalyze(word, sr);
    float fused = PROSODY_WORD_WEIGHT * sr.score + PROSODY_TONE_WEIGHT * tone;
    if (fused > 1.0f) fused = 1.0f;
    if (fused < -1.0f) fused = -1.0f;
    logEmo(res.status == KWS_OK ? "WORD" : (relaxed ? "TONE_RELAX" : "TONE_AMBIG"), word, sr.score, tone, fused);
    prosodyLearn(pf, fabsf(tone) > PROSODY_STRONG_TONE);   // 语气强烈时不更新基线
    applyEmotion(word, fused, (res.status == KWS_OK) ? SRC_WORD : SRC_TONE_ASSIST, kind, now);
    return;
  }

  // ---- ② 首句校准（仅当用户跳过了引导且从未校准时触发）：临时记下并保存，提示可去菜单重校 ----
  if (pf.valid && !gProsodyHadBaseline) {
    prosodyLearn(pf, false);
    if (prosodyBaselineReady()) {
      float bf0, bvar, brate, bloud;
      prosodyGetBaseline(bf0, bvar, brate, bloud);
      prefsSaveVoiceBase(bf0, bvar, brate, bloud, prosodyBaselineCount());
    }
    bool skipSnd = gEchoPending;
    gEchoPending = false;
    if (!skipSnd) soundPlay(SND_NEUTRAL);
    enterReact(REACT_NEUTRAL, "", "已记下声音 可去菜单校准", REACT_SHORT_MS, now);
    return;
  }

  // ---- ③ 词没听懂，但语气够明确：只靠语气喂养（正负不对称门限，平淡区间不惩罚）----
  bool tonePos = tone >= PROSODY_MIN_TONE;
  bool toneNeg = tone <= -PROSODY_NEG_MIN_TONE;
  if (pf.valid && (tonePos || toneNeg)) {
    logEmo("TONE_ONLY", "-", 0.0f, tone, tone);
    prosodyLearn(pf, fabsf(tone) > PROSODY_STRONG_TONE);
    applyEmotion("语气", tone, SRC_TONE_ONLY, kind, now);
    return;
  }

  // ---- ④ 平淡/中性语音：模仿语气与节奏回话、平稳学习基线，不扣心情也不多擦 Flash ----
  if (pf.valid && !pf.clipped) {
    logEmo("TONE_FLAT", "-", 0.0f, tone, 0.0f);
    prosodyLearn(pf, false);
    noteInteract(now);
    gLastToneKind = TONE_FLAT;
    bool skipSnd = gEchoPending;
    gEchoPending = false;
    if (!skipSnd) soundPlay(SND_NEUTRAL);
    fxSpawn(FX_NOTE, 2, (int16_t)((gPlantBaseX + 24) * 2), 110, 30, 15);
    const char *reply = "嗯…我听着呢";
    if (gLastWasQuestion) {
      reply = (gMimicLineIdx++ & 1) ? "嗯? 你在问我吗~" : "哔哩? 像在问我呀!";
    } else if (pf.rate >= 5.8f) {
      reply = "嘀嘀嘀! 你说得好快呀!";
    } else if (gEchoAlways) {
      static const char *const MIMIC_FLAT[3] = {"嘀嘀~ 我在学你说话!", "哔哩~ 嗯嗯我听着呢", "模仿你~ 再多聊聊吧"};
      reply = MIMIC_FLAT[gMimicLineIdx++ % 3];
    }
    enterReact(REACT_NEUTRAL, "", reply, REACT_SHORT_MS, now);
    return;
  }

  // ---- ⑤ 没听清：削波优先给提示（离麦克风太近/声音太大）----
  prosodyLearn(pf, false);
  soundPlay(SND_NOVOICE);
  if (pf.clipped) {
    enterReact(REACT_NOVOICE, "", "声音太大啦 离我远一点", REACT_SHORT_MS, now);
    return;
  }
  if (res.status == KWS_UNKNOWN) {
    enterReact(REACT_UNKNOWN, "", "这句话我还没学会…", REACT_SHORT_MS, now);
    return;
  }
  enterReact(REACT_NOVOICE, "", "我没听清…再说一次吧", REACT_SHORT_MS, now);
}

// =====================================================================
// 气泡 / 反应 / 升级
// =====================================================================
static void enterReact(ReactKind kind, const char *userLine, const char *petLine, uint32_t durationMs, uint32_t now) {
  gReactKind = kind;
  copyUtf8(gUserLine, sizeof(gUserLine), userLine ? userLine : "");
  copyUtf8(gPetLine, sizeof(gPetLine), petLine ? petLine : "");
  gReactDurationMs = durationMs;
  gMode = APP_REACT;
  gModeStartMs = now;
  if (gUserLine[0]) {
    // 先显示「你: 词 +0.93」，延迟后切宠物回复
    bubbleSet(gUserLine, now, BUBBLE_FAST_CHAR_MS);
    gReactShowingPet = false;
    gReactPhase2Ms = now + ((durationMs > 800) ? (durationMs - 800 > REACT_USER_PHASE_MS ? REACT_USER_PHASE_MS : durationMs - 800) : durationMs / 2);
  } else {
    // 没有用户句子（没听清/没学会/教学）：直接显示宠物台词
    bubbleSet(gPetLine, now, BUBBLE_REPLY_CHAR_MS);
    gReactShowingPet = true;
    gReactPhase2Ms = 0;
  }
  if (debugOn()) {
    Serial.print(F("[REACT] start kind=")); Serial.print(reactName(kind));
    Serial.print(F(" dur=")); Serial.print(durationMs);
    Serial.print(F(" user=\"")); Serial.print(gUserLine);
    Serial.print(F("\" pet=\"")); Serial.print(gPetLine); Serial.println(F("\""));
  }
}

static void enterUpgrade(const FeedOutcome &o, const char *userLine, uint32_t now) {
  gUpgradeStage = o.newStage;
  copyUtf8(gUserLine, sizeof(gUserLine), userLine ? userLine : "");
  // 升级台词：我又长大啦! 现在是「发芽」!（字库已包含全部用字）
  snprintf(gUpgradePetLine, sizeof(gUpgradePetLine), "我又长大啦! 现在是「%s」!", petStageName(o.newStage));
  gReactKind = REACT_POS;
  gMode = APP_UPGRADE;
  gModeStartMs = now;
  gReactShowingPet = false;
  gReactPhase2Ms = now + UPGRADE_SWAP_MS;
  bubbleSet(gUserLine[0] ? gUserLine : gUpgradePetLine, now, BUBBLE_FAST_CHAR_MS);

  // 升级音效：6 音 fanfare，按阶段变调
  soundPlay(SND_UPGRADE, soundUpgradeSemis(o.newStage));
  // 升级粒子：星星 + 爱心 + 音符 + 成长水滴
  fxSpawn(FX_STAR, 8, 160, 108, 54, 38);
  fxSpawn(FX_HEART, 5, 160, 118, 50, 28);
  fxSpawn(FX_NOTE, 4, 160, 110, 56, 24);
  fxSpawn(FX_DROP, 3, 160, 112, 40, 20);
  if (debugOn()) {
    Serial.print(F("[UPGRADE] from=")); Serial.print(o.oldStage);
    Serial.print(F(" to=")); Serial.print(o.newStage);
    Serial.print(F(" name=")); Serial.print(petStageName(o.newStage));
    Serial.print(F(" growth=")); Serial.print(petGetStats().growth);
    Serial.print(F(" jingleSemis=")); Serial.println(soundUpgradeSemis(o.newStage));
  }
}

// =====================================================================
// 聆听与识别流程
// =====================================================================
// 是否正处于「对话」中（聆听 / 识别 / 反应动画 / 升级动画）
static bool talkInProgress() {
  return gMode == APP_LISTENING || gMode == APP_RECOGNIZING ||
         gMode == APP_REACT || gMode == APP_UPGRADE;
}

// 立刻退出对话：丢弃正在录的音频、停音效、清粒子、回到待机
static void abortConversation(uint32_t now) {
  AppMode wasMode = gMode;                // 记下退出前的状态，日志里才看得出是从哪一步退的
  if (gMode == APP_LISTENING) {
    audioStopRecording();      // 这段录音直接丢掉，不识别也不喂养
  }
  soundStop();
  fxClear();
  gMode = APP_IDLE;
  gModeStartMs = now;
  gReactPhase2Ms = 0;
  gReactShowingPet = false;
  gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS;
  bubbleSet("好的 先这样", now, BUBBLE_FAST_CHAR_MS);
  soundPlay(SND_CLICK);
  rendererMarkAllDirty();
  if (debugOn()) {
    Serial.print(F("[TALK] aborted by user from=")); Serial.println(modeName(wasMode));
  }
}

// 识别是阻塞的（150~400ms），这期间主循环读不到按键，快速点一下会被整段吞掉。
// 所以在识别结束后补查一次 C 键：按着就立刻作废退出，不会出现「已经喂了又退」。
static bool cancelKeyHeld() {
  bool sim = gSimCancelHeld;
  gSimCancelHeld = false;                     // 只生效一次，免得忘了关导致以后全部作废
  if (sim) return true;
  if (digitalRead(gBtnC.pin) != LOW) return false;
  delay(8);                                   // 简单去抖：8ms 后仍是低电平才算真按下
  return digitalRead(gBtnC.pin) == LOW;
}

// 对话中按 A/OK（单键，不再需要连按）：
//   聆听中 → 提前结束录音并识别（保留原有手感）
//   反应 / 升级动画中 → 跳过动画直接回待机（喂养结果已经算好落盘，不会丢）
static void handleTalkKey(uint32_t now) {
  if (gMode == APP_LISTENING) {
    if ((uint32_t)(now - gModeStartMs) >= LISTEN_EARLY_STOP_MS) {
      stopListeningAndProcess(now);
    } else {
      bubbleSet("我在听… 按C取消", now, 0);   // 刚开始录音就按 A：提示真正的取消键
      soundPlay(SND_CLICK);
    }
    return;
  }
  abortConversation(now);                     // 动画中：直接跳过
}

static void startListening(ListenPurpose purpose, uint32_t now) {
  if (gMode == APP_LISTENING || gMode == APP_RECOGNIZING || gMode == APP_UPGRADE) return;
  soundStop();           // 先静音蜂鸣器，避免被麦克风录进去
  fxClear();
  gListenPurpose = purpose;
  gMode = APP_LISTENING;
  gModeStartMs = now;
  gLastListenLevel = 0;
  if (purpose == LISTEN_FEED) {
    bubbleSet("我在听… 按C取消", now, 0);    // 立即整句显示
  } else if (purpose == LISTEN_SAMPLE) {
    bubbleSet("采样中… 按C取消", now, 0);
  } else if (purpose == LISTEN_CALIB) {
    bubbleSet((gCalibStep == 0) ? "平淡说: 你好呀 (C取消)" : "平淡说: 今天天气不错", now, 0);
  } else {
    bubbleSetFmt(now, 0, "请说: %s 按C取消", kwsWordText((uint8_t)gTeachWord));
  }
  audioStartRecording();
  if (debugOn()) {
    const char *pn = (purpose == LISTEN_FEED) ? "FEED" :
                     (purpose == LISTEN_SAMPLE) ? "SAMPLE" :
                     (purpose == LISTEN_CALIB) ? "CALIB" : "TEACH";
    Serial.print(F("[LISTEN] start purpose=")); Serial.print(pn);
    Serial.print(F(" word=")); Serial.print(gTeachWord);
    Serial.print(F(" tpl=")); Serial.print(kwsBuiltinTemplateCount());
    Serial.print(F(" userTpl=")); Serial.println(kwsUserTemplateCount());
  }
}

static void stopListeningAndProcess(uint32_t now) {
  (void)now;
  uint32_t samples = audioStopRecording();
  if (debugOn()) {
    Serial.print(F("[LISTEN] stop samples=")); Serial.print(samples);
    Serial.print(F(" ms=")); Serial.print(samples * 1000UL / MIC_SAMPLE_RATE);
    Serial.print(F(" sample_rate_expected=8000")); Serial.println();
    // 临时诊断：观察麦克风缓冲的原始范围（若全 0 说明 ADC1 采样未工作）
    int16_t mn = 32767, mx = -32768;
    for (uint32_t i = 0; i < samples; i++) {
      int16_t v = gMicBuf[i];
      if (v < mn) mn = v;
      if (v > mx) mx = v;
    }
    Serial.print(F("[MIC] min=")); Serial.print(mn); Serial.print(F(" max=")); Serial.print(mx);
    Serial.print(F(" buf0=")); Serial.print(gMicBuf[0]); Serial.print(F(" buf16=")); Serial.print(gMicBuf[16]);
    Serial.print(F(" adcInt=0x")); Serial.print(ADC1->INTFLAG.reg, HEX);
    Serial.print(F(" adcStatus=0x")); Serial.print(ADC1->STATUS.reg, HEX);
    Serial.print(F(" adcInput=0x")); Serial.print(ADC1->INPUTCTRL.reg, HEX);
    Serial.print(F(" adcCtrla=0x")); Serial.println(ADC1->CTRLA.reg, HEX);
  }

  // ---------- 分支 0：声音采样室 → 只分析不喂养，结果显示在面板里 ----------
  if (gListenPurpose == LISTEN_SAMPLE) {
    uint32_t t = millis();
    KwsResult res;
    kwsRecognize(gMicBuf, samples, res);
    if (cancelKeyHeld()) {                    // 采样室同样支持按 C 作废
      if (debugOn()) Serial.println(F("[TALK] cancelled during recognize"));
      abortConversation(t);
      return;
    }
    logKws(res);
#if PROSODY_ENABLE
    ProsodyFeat pf;
    prosodyAnalyze(gMicBuf, samples, pf);
    float tone = prosodyValence(pf);
    ToneKind kind = prosodyToneKind(pf, tone);
    logProsody(pf, tone, kind);
    gSamplePf = pf;
    gSampleTone = tone;
    gSampleKind = kind;
#else
    ProsodyFeat pf;
    memset(&pf, 0, sizeof(pf));
    float tone = 0.0f;
    ToneKind kind = TONE_FLAT;
    gSamplePf = pf;
    gSampleTone = tone;
    gSampleKind = kind;
#endif
    gSampleKws = res;
    gSampleHas = true;
    playToneEcho();                             // 采样室：把你的语调哼回来一遍，当回放用
    gMode = APP_IDLE;
    gModeStartMs = t;
    gNextIdleBubbleMs = t + IDLE_BUBBLE_MIN_MS;
    char line[64];
    if (res.status == KWS_OK) snprintf(line, sizeof(line), "听到:%s 语气%+.2f", res.text, (double)tone);
    else snprintf(line, sizeof(line), "语气%+.2f %s", (double)tone, toneKindName(kind));
    bubbleSet(line, t, 0);
    soundPlay(SND_TAP);
    return;
  }

  // ---------- 分支 0b：声音校准 → 采两句平淡朗读取均值，立刻落盘到内部 Flash ----------
  if (gListenPurpose == LISTEN_CALIB) {
    uint32_t t = millis();
    if (cancelKeyHeld()) {
      if (debugOn()) Serial.println(F("[TALK] cancelled during calib"));
      abortConversation(t);
      return;
    }
    ProsodyFeat pf;
    prosodyAnalyze(gMicBuf, samples, pf);
    if (debugOn()) {
      Serial.print(F("[CALIB] step=")); Serial.print((int)gCalibStep + 1);
      Serial.print(F("/")); Serial.print(CALIB_SENTENCES);
      Serial.print(F(" valid=")); Serial.print(pf.valid ? 1 : 0);
      Serial.print(F(" voiced=")); Serial.print(pf.voiced);
      Serial.print(F(" clip=")); Serial.print(pf.clipped ? 1 : 0);
      Serial.print(F(" f0=")); Serial.print(pf.f0Mean, 1);
      Serial.print(F(" var=")); Serial.print(pf.f0Range, 2);
      Serial.print(F(" rate=")); Serial.print(pf.rate, 2);
      Serial.print(F(" loud=")); Serial.println(pf.rmsMean, 0);
    }
    gMode = APP_IDLE;
    gModeStartMs = t;
    gPanelSigValid = false;
    gNextIdleBubbleMs = t + IDLE_BUBBLE_MIN_MS;
    if (pf.clipped) {
      soundPlay(SND_NOVOICE);
      bubbleSet("声音太大 离远点再试", t, 0);
      return;
    }
    if (!pf.valid || pf.voiced < 3) {
      soundPlay(SND_NOVOICE);
      bubbleSet("没听清 再按A说一次", t, 0);
      return;
    }
    // 记录有效平淡样本
    if (gCalibStep >= CALIB_SENTENCES) gCalibStep = 0;
    gCalibSamples[gCalibStep++] = pf;
    if (gCalibStep < CALIB_SENTENCES) {
      soundPlay(SND_TAP);
      bubbleSet("第1句好了! 按A说第2句", t, 0);
      return;
    }
    // 两句全部采完：求均值建立稳健基线并持久化到 0x7C200
    float f0 = 0.0f, var = 0.0f, rate = 0.0f, loud = 0.0f;
    for (uint8_t i = 0; i < CALIB_SENTENCES; i++) {
      f0 += gCalibSamples[i].f0Mean;
      var += gCalibSamples[i].f0Range;
      rate += gCalibSamples[i].rate;
      loud += gCalibSamples[i].rmsMean;
    }
    f0 /= (float)CALIB_SENTENCES;
    var /= (float)CALIB_SENTENCES;
    rate /= (float)CALIB_SENTENCES;
    loud /= (float)CALIB_SENTENCES;
    if (loud < 150.0f) loud = 150.0f;
    if (loud > 900.0f) loud = 900.0f;
    prosodySetBaseline(f0, var, rate, loud, CALIB_SENTENCES);
    prefsSaveVoiceBase(f0, var, rate, loud, CALIB_SENTENCES);
    if (!prefsOnboardDone()) prefsSetOnboardDone(true);
    soundPlay(SND_TEACH);
    fxSpawn(FX_STAR, 6, 200, 110, 40, 28);
    fxSpawn(FX_HEART, 3, 200, 120, 32, 20);
    if (debugOn()) {
      Serial.print(F("[CALIB] saved base f0=")); Serial.print(f0, 1);
      Serial.print(F(" var=")); Serial.print(var, 2);
      Serial.print(F(" rate=")); Serial.print(rate, 2);
      Serial.print(F(" loud=")); Serial.println(loud, 0);
    }
    if (gCalibFromGuide) {
      gCalibFromGuide = false;
      appSetApp(APPID_FEED, t);
      bubbleSet("校准完成! 按A说说话", t, BUBBLE_CHAR_MS);
    } else {
      bubbleSet("校准完成! 已保存", t, BUBBLE_CHAR_MS);
    }
    return;
  }

  // ---------- 分支 A：教学录音 → 只提取个人模板，不参与喂养 ----------
  if (gListenPurpose == LISTEN_TEACH) {
    uint16_t frames = 0;
    KwsStatus st = kwsTeachFromAudio(gMicBuf, samples, (uint8_t)gTeachWord, frames);
    uint32_t t = millis();
    if (cancelKeyHeld()) {                    // 教词途中按 C → 不写入个人声纹
      if (debugOn()) Serial.println(F("[TALK] cancelled during teach"));
      abortConversation(t);
      return;
    }
    if (debugOn()) {
      Serial.print(F("[TEACH] status=")); Serial.print(kwsStatusName(st));
      Serial.print(F(" word=")); Serial.print((int)gTeachWord);
      Serial.print(F(" text=")); Serial.print(kwsWordText((uint8_t)gTeachWord));
      Serial.print(F(" frames=")); Serial.println(frames);
    }
    if (st == KWS_OK) {
      // 立刻落盘到内部 Flash，掉电后不用重新教
      bool saved = kwsSaveUserTemplates();
      if (debugOn()) { Serial.print(F("[TEACH] saved=")); Serial.println(saved ? 1 : 0); }
      soundPlay(SND_TEACH);
      enterReact(REACT_TEACH_OK, "", "教学完成! 说一句试试", REACT_SHORT_MS, t);
    } else {
      soundPlay(SND_NOVOICE);
      enterReact(REACT_TEACH_FAIL, "", "没听到…再试一次", REACT_SHORT_MS, t);
    }
    return;
  }

  // ---------- 分支 B：喂养录音 → 先切到 RECOGNIZING 并刷新提示，再同步识别 ----------
  gMode = APP_RECOGNIZING;
  gModeStartMs = millis();
  bubbleSet("让我想想…", gModeStartMs, 0);
  appRender(gModeStartMs);
  appRender(now);
  rendererCommit(now);  // 立即让用户看到“让我想想…”

  if (gAutoDump) dumpPcmHex(samples);   // 调试：先把原始录音导出，再做识别

  KwsResult res;
  kwsRecognize(gMicBuf, samples, res);
  uint32_t t = millis();
  if (cancelKeyHeld()) {                    // 识别期间按住了 C → 这次录音作废
    if (debugOn()) Serial.println(F("[TALK] cancelled during recognize"));
    abortConversation(t);
    return;
  }
  logKws(res);
  if (res.status == KWS_OK && res.wordId < 16) wordCountAdd(res.wordId);   // 词频：跨代传承挑「最常听到的词」

#if PROSODY_ENABLE
  // 同一段录音再提一次韵律特征（音高/起伏/语速/响度/停顿/削波），
  // 用来给 KWS 做歧义消解与阈值放宽；词完全听不懂时也能靠语气喂养
  ProsodyFeat pf;
  gProsodyHadBaseline = prosodyBaselineReady();   // 首句还没有基线 → 只用来校准
  prosodyAnalyze(gMicBuf, samples, pf);
  float tone = prosodyValence(pf);
  ToneKind kind = prosodyToneKind(pf, tone);
  gLastProsody = pf;
  gLastTone = tone;
  gProsodyHas = true;
  logProsody(pf, tone, kind);
  t = millis();
  handleSpeech(res, pf, tone, kind, t);
#else
  if (res.status == KWS_OK) {
    processUserSentence(res.text, true, t);
    return;
  }
  if (res.status == KWS_UNKNOWN) {
    soundPlay(SND_NOVOICE);
    enterReact(REACT_UNKNOWN, "", "这句话我还没学会…", REACT_SHORT_MS, t);
    return;
  }
  // NO_VOICE / TOO_SHORT / ERROR 统一按没听清处理
  soundPlay(SND_NOVOICE);
  enterReact(REACT_NOVOICE, "", "我没听清…再说一次吧", REACT_SHORT_MS, t);
#endif
}

// 统一的情绪落地：分数 → 数值增减 → 存档 → 升级/反应动画
//   displayText：气泡里回显的「你说了什么」（词，或纯语气时的「语气」）
//   score      ：最终情绪分 -1..+1（词级分与语气分融合后的结果）
//   src        ：判定来源，决定宠物台词是「听懂了词」还是「只听出语气」
//   kind       ：语气类型（吼叫/低落…），纯语气时用来挑更贴切的台词
static void applyEmotion(const char *displayText, float score, SpeechSource src, ToneKind kind, uint32_t now) {
  bool skipSnd = gEchoPending;                  // 这一轮已经哼过回声了，反应音效让位
  gEchoPending = false;
  gLastToneKind = kind;                         // 记下语气，花园花色要用
  noteInteract(now);
  FeedOutcome o = petApplySentiment(score, now);
  logFeed(o, src == SRC_TONE_ONLY ? "tone" : "sentence");
  saveNow(o.upgraded ? "UPGRADE" : "FEED");

  // 气泡回显：你: 句子 +0.93
  char userLine[80];
  snprintf(userLine, sizeof(userLine), "你: %s %+.2f", displayText, score);

  if (o.upgraded) {
    enterUpgrade(o, userLine, now);
    return;
  }

  // 非升级反应：按判定选择音效、粒子与宠物台词
  const char *petLine = "";
  ReactKind rk;
  uint32_t dur;
  if (o.judgment > 0) {
    rk = REACT_POS;
    dur = REACT_DURATION_MS;
    if (src == SRC_TONE_ONLY) {
      // 模仿语气回话：根据疑问调/语速/开心程度选最有灵气的台词
      if (gLastWasQuestion) petLine = "哔哩? 你在问我吗~";
      else if (gLastProsody.rate >= 5.8f) petLine = "嘀嘀嘀! 你好开心呀!";
      else petLine = "哔哩~ 学你语气! 好开心!";
    } else {
      static const char *const POS_LINES[3] = {"谢谢你! 好开心!", "最喜欢你了!", "水流进心里了!"};
      petLine = POS_LINES[petGetStats().positives % 3];
    }
    if (!skipSnd) soundPlay(SND_HAPPY);
    fxSpawn(FX_HEART, 5, 160, 120, 48, 26);
    fxSpawn(FX_NOTE, 4, 160, 110, 55, 22);
    fxSpawn(FX_STAR, 3, 160, 105, 45, 25);
    fxSpawn(FX_DROP, 2, 160, 118, 36, 18);
  } else if (o.judgment < 0) {
    rk = REACT_NEG;
    dur = REACT_DURATION_MS;
    if (src == SRC_TONE_ONLY) {
      // 吼叫 vs 低落：语气类型不同，台词也不同
      petLine = (kind == TONE_SHOUT) ? "呀! 吓我一跳…别凶嘛"
              : ((kind == TONE_SAD) ? "呜~ 听起来好累…抱抱你" : "呜…好难过…");
    } else {
      static const char *const NEG_LINES[3] = {"呜…好难过…", "别这样对我…", "叶子都蔫了…"};
      petLine = NEG_LINES[petGetStats().negatives % 3];
    }
    if (!skipSnd) soundPlay(SND_SAD);
    fxSpawn(FX_TEAR, 4, 160, 126, 26, 16);
    fxSpawn(FX_LEAF, 2, 160, 120, 36, 15);
  } else {
    rk = REACT_NEUTRAL;
    dur = REACT_SHORT_MS;
    petLine = "嗯…我听着呢";
    if (!skipSnd) soundPlay(SND_NEUTRAL);
    fxSpawn(FX_NOTE, 1, 160, 110, 30, 15);
  }
  enterReact(rk, userLine, petLine, dur, now);
}

// 对一句已识别/注入的文本执行：词典情感判定 → 状态更新 → 存档 → 反应/升级
static void processUserSentence(const char *text, bool fromKws, uint32_t now) {
  (void)fromKws;
  noteInteract(now);
  if (castSpell(text, now)) return;             // 命中隐藏咒语：这句话不走普通喂养
  SentimentResult sr;
  sentimentAnalyze(text, sr);
  logSent(text, sr);
  applyEmotion(text, sr.score, SRC_TEXT, TONE_FLAT, now);
}

// 外部注入句子（串口 sim / B、C 快捷键）：跳过语音识别，直接走情感与喂养链路
static void injectSentence(const char *text, uint32_t now) {
  if (gMode == APP_LISTENING) {
    audioStopRecording();
    if (gListenPurpose == LISTEN_TEACH) {
      // 中断教学录音，直接回到空闲再注入
    }
  }
  soundStop();
  fxClear();
  if (debugOn()) { Serial.print(F("[SIM] sentence=")); Serial.println(text); }
  processUserSentence(text, false, now);
}

// =====================================================================
// 睡眠 / 唤醒 / 摇一摇 / 时间快进
// =====================================================================
static void enterSleep(uint32_t now) {
  if (gMode == APP_LISTENING) audioStopRecording();
  soundStop();
  petSetSleeping(true);
  gMode = APP_SLEEP;
  gModeStartMs = now;
  gDarkSinceMs = 0;
  gBrightSinceMs = 0;
  gLastZzzMs = now;
  fxClear();
  bubbleSet("晚安…", now, BUBBLE_REPLY_CHAR_MS);
  if (debugOn()) Serial.println(F("[SLEEP] enter (dark -> doze)"));
}

static void wakeUp(uint32_t now, bool sayMorning) {
  petSetSleeping(false);
  gMode = APP_IDLE;
  gModeStartMs = now;
  gDarkSinceMs = 0;
  gBrightSinceMs = 0;
  gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS;
  if (sayMorning) {
    bubbleSet("早安", now, 0);
    soundPlay(SND_CLICK);
  } else {
    bubbleSet("按A说说话", now, 0);
  }
  if (debugOn()) { Serial.print(F("[SLEEP] wake morning=")); Serial.println(sayMorning ? 1 : 0); }
}

// 轻摇花盆互动：仅在待机/睡眠时生效，不打断聆听、识别、升级
static void appShake(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[SHAKE] ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  // 轻摇：给角色整体一个小冲量（只会晃一下，不会撞到边框）
  {
    float t = sensorsTiltX();
    int8_t dir = (t > 0.05f) ? 1 : ((t < -0.05f) ? -1 : (random(2) ? 1 : -1));
    gBodyVx += (float)dir * SHAKE_BODY_IMPULSE;
    gBodyW += (float)dir * SHAKE_ANG_IMPULSE;
  }
  soundPlay(SND_DIZZY);                 // 摇晃 → 眩晕音效（两个音来回晃）
  fxClear();
  exprSet(FRAME_DIZZY, DIZZY_MS, now);  // 眩晕表情
  fxSpawn(FX_LEAF, 4, 160, 100, 44, 22);                                  // 被晃掉的叶子
  fxSpawn(petGetStats().stage >= 3 ? FX_PETAL : FX_STAR, 3, 160, 96, 44, 18);  // 有花就掉花瓣
  bool bonus = false;
  if ((uint32_t)(now - gLastShakeBonusMs) >= SHAKE_BONUS_COOLDOWN_MS) {
    gLastShakeBonusMs = now;
    petAddMood(SHAKE_MOOD_BONUS, now);
    saveNow("SHAKE");
    bonus = true;
  }
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet(pickLine(DIZZY_LINES, 2), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) {
    Serial.print(F("[SHAKE] forced=")); Serial.print(forced ? 1 : 0);
    Serial.print(F(" moodBonus=")); Serial.println(bonus ? 1 : 0);
    logStatus("SHAKE");
  }
}

// ---------------------------------------------------------------------
// 体感交互：表情 / 台词 / 物理 / 各手势反应
// ---------------------------------------------------------------------
// 触发一个表情帧：在 ms 毫秒内覆盖正常姿态选帧（升级动画期间不覆盖）
static void exprSet(uint8_t frame, uint32_t ms, uint32_t now) {
  gExprFrame = frame;
  gExprUntilMs = now + ms;
}

// 从台词库里轮换取一句（确定性轮换，便于验收时复现）
static const char *pickLine(const char *const *lines, uint8_t n) {
  gGestureIdx = (uint8_t)((gGestureIdx + 1) % n);
  return lines[gGestureIdx];
}

// 体感物理：弹簧阻尼摆动 + 竖直弹跳 + 失重上浮（每帧调用，dt 限幅 0.2s 防卡顿后爆炸）
static void physicsUpdate(uint32_t now) {
  float dt = (float)(now - gPhysLastMs) / 1000.0f;
  gPhysLastMs = now;
  if (dt < 0.0f) dt = 0.0f;
  if (dt > 0.2f) dt = 0.2f;

  // 1) 倾斜 → 目标位移：植物像不倒翁一样保持竖直，所以摆动方向与倾斜相反
  float tilt = sensorsTiltX();
  float target = tilt * (float)TILT_SWAY_MAX_PX * TILT_SWAY_SIGN_RUNTIME;
  // 半隐式欧拉积分弹簧：a = k·(target - x) - c·v
  float acc = (target - gSwayPos) * SWAY_SPRING_K - gSwayVel * SWAY_SPRING_D;
  gSwayVel += acc * dt;
  gSwayPos += gSwayVel * dt;
  if (gSwayPos > 12.0f) { gSwayPos = 12.0f; gSwayVel = 0.0f; }   // 限幅，避免画到屏幕外
  if (gSwayPos < -12.0f) { gSwayPos = -12.0f; gSwayVel = 0.0f; }

  // 2) 竖直弹跳：重力向下（+Y），落地后按 38% 速度反弹，形成「咚、咚」
  if (gBounceY != 0.0f || gBounceVy != 0.0f) {
    gBounceVy += BOUNCE_GRAVITY * dt;
    gBounceY += gBounceVy * dt;
    if (gBounceY >= 0.0f) {
      gBounceY = 0.0f;
      if (gBounceVy > 30.0f) gBounceVy = -gBounceVy * 0.38f;
      else gBounceVy = 0.0f;
    }
  }

  // 3) 失重上浮：举高时缓慢飘起（指数趋近），落下时由落地弹跳接住
  float floatTarget = sensorsIsWeightless() ? -(float)LIFT_FLOAT_PX : 0.0f;
  gFloatY += (floatTarget - gFloatY) * min(1.0f, dt * 9.0f);
  if (floatTarget == 0.0f && gFloatY > -0.05f) gFloatY = 0.0f;

  // 4) 角色整体的「重力」：倾斜量相当于重力方向，把它拽向低的一侧并整体歪过去；
  //    归位弹簧带阻尼（欠阻尼）→ 冲过头会撞上屏幕边框，撞到就反弹并触发撞击动画
  // 先过死区：轻微倾斜（|tilt| < BODY_TILT_DEADZONE，约 18°）只让植物摆动，角色整体纹丝不动；
  // 超过死区后线性放大到满幅，避免「一倾斜就滑走」过于敏感
  float bt = tilt;
  if (bt > BODY_TILT_DEADZONE) bt = (bt - BODY_TILT_DEADZONE) / (1.0f - BODY_TILT_DEADZONE);
  else if (bt < -BODY_TILT_DEADZONE) bt = (bt + BODY_TILT_DEADZONE) / (1.0f - BODY_TILT_DEADZONE);
  else bt = 0.0f;
  if (bt > 1.0f) bt = 1.0f;
  if (bt < -1.0f) bt = -1.0f;
  // 目标位置比边框留 4px 余量：倾斜到底时角色「贴」在边框内侧，只有冲过头的那一下会撞上
  // 面板打开时植物让到右侧，可用滑动范围相应收窄，保证不会滑出屏幕
  float slideMax = (float)(BODY_SLIDE_MAX_PX - (gPlantBaseX - UI_PLANT_X));
  float bodyTarget = bt * (slideMax - 4.0f);
  float bodyAcc = (bodyTarget - gBodyX) * BODY_SPRING_K - gBodyVx * BODY_SPRING_D;
  gBodyVx += bodyAcc * dt;
  gBodyX += gBodyVx * dt;
  float degTarget = bt * BODY_MAX_DEG;
  float degAcc = (degTarget - gBodyDeg) * BODY_SPRING_K - gBodyW * BODY_SPRING_D;
  gBodyW += degAcc * dt;
  gBodyDeg += gBodyW * dt;
  if (gBodyDeg > 32.0f) { gBodyDeg = 32.0f; gBodyW = 0.0f; }     // 倾角限幅，避免翻倒穿帮
  if (gBodyDeg < -32.0f) { gBodyDeg = -32.0f; gBodyW = 0.0f; }
  // 撞边框：位移到极限且仍在向外运动 → 反弹 + 撞击动画
  if (gBodyX >= slideMax && gBodyVx > 0.0f) {
    gBodyX = slideMax;
    appBonk(1, fabsf(gBodyVx), now);
  } else if (gBodyX <= -slideMax && gBodyVx < 0.0f) {
    gBodyX = -slideMax;
    appBonk(-1, fabsf(gBodyVx), now);   // 注意取绝对值：向左撞时速度是负数
  }
}

// 撞到屏幕边框：物理反弹一定生效；动画（星星/音效/表情/台词）只在待机/睡眠时播，避免打断核心闭环
static void appBonk(int8_t dir, float speed, uint32_t now) {
  gBodyVx = -gBodyVx * BONK_RESTITUTION;                       // 反弹
  gBodyW += -(float)dir * (float)SHAKE_ANG_IMPULSE * 0.8f;      // 撞击让顶部反向回弹
  if (speed < (float)BONK_MIN_SPEED) return;                    // 太慢不算撞（只是贴着边框）
  if ((uint32_t)(now - gLastBonkMs) < BONK_COOLDOWN_MS) return; // 连续撞击限频
  gLastBonkMs = now;
  gBonkCount++;
  if (gMode != APP_IDLE && gMode != APP_SLEEP) return;
  if (gMode == APP_SLEEP) wakeUp(now, false);
  int16_t ix = (dir > 0) ? 316 : 4;                             // 撞击点：屏幕右/左边框（屏幕像素）
  fxSpawn(FX_STAR, BONK_STAR_COUNT, ix, 120, 8, 44);
  soundPlay(SND_BONK);
  exprSet(FRAME_SURPRISE, SURPRISE_MS, now);
  bubbleSet(pickLine(BONK_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
  gMode = APP_IDLE;
  gModeStartMs = now;
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) {
    Serial.print(F("[BONK] dir=")); Serial.print(dir);
    Serial.print(F(" speed=")); Serial.print(speed, 0);
    Serial.print(F(" count=")); Serial.println(gBonkCount);
  }
}

// 用力摇晃：给角色一个大的速度/角速度冲量，把它甩向低的一侧 → 撞边框 → 撞击动画
// ---- 画圈 → 旋风：整株绕盆底转一整圈，叶子螺旋飞出 ----
static void appSpin(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[SPIN] ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  fxClear();
  gSpinning = true;                              // appRender 里按 SPIN_MS 把整株转到 360°
  gSpinStartMs = now;
  soundPlay(SND_SPIN);
  exprSet(FRAME_GIGGLE, SPIN_MS, now);
  // 分三批叶子/花瓣，越往后越高，看起来像被风卷起来
  for (uint8_t i = 0; i < 3; i++) {
    fxSpawn(petGetStats().stage >= 3 ? FX_PETAL : FX_LEAF, 3, 160, (int16_t)(92 + i * 8), 62, 14);
  }
  fxSpawn(FX_STAR, 4, 160, 100, 60, 24);
  if ((uint32_t)(now - gLastSpinBonusMs) >= SPIN_BONUS_COOLDOWN_MS) {
    gLastSpinBonusMs = now;
    petAddMood(SPIN_MOOD_BONUS, now);
    saveNow("SPIN");
  }
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet(pickLine(SPIN_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) Serial.println(F("[SPIN] start"));
}

// ---- 摇篮 → 哄睡：慢慢摇着摇着就睡着了 ----
static void appRock(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[ROCK] ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) {                      // 已经睡了：再摇就再哼一遍摇篮曲
    soundPlay(SND_LULLABY);
    bubbleSet("嗯…", now, BUBBLE_FAST_CHAR_MS);
    if (debugOn()) Serial.println(F("[ROCK] already asleep, lullaby again"));
    return;
  }
  enterSleep(now);                               // 先入睡（它会停掉当前声音并清粒子）
  soundPlay(SND_LULLABY);                        // 摇篮曲必须放在 enterSleep 之后，否则会被掐掉
  fxSpawn(FX_ZZZ, 3, 160, 70, 30, 14);
  bubbleSet(pickLine(ROCK_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
  if ((uint32_t)(now - gLastRockBonusMs) >= ROCK_BONUS_COOLDOWN_MS) {
    gLastRockBonusMs = now;
    petAddMood(ROCK_MOOD_BONUS, now);
    saveNow("ROCK");
  }
  if (debugOn()) Serial.println(F("[ROCK] lullaby -> sleep"));
}

// ---- 三连击 → 晕：连敲三下，它会晕 ----
static void appTripleTap(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[TAP] triple ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  fxClear();
  soundPlay(SND_DIZZY);
  exprSet(FRAME_DIZZY, DIZZY_MS, now);
  fxSpawn(FX_STAR, 6, 160, 96, 56, 20);
  gSwayVel += (random(2) ? 40.0f : -40.0f);      // 横向晃一下
  gBounceVy = -BOUNCE_V_TAP;                     // 原地弹一下
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet(pickLine(TRIPLE_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) Serial.println(F("[TAP] triple"));
}

static void appHardShake(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[SHAKE] hard ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  float t = sensorsTiltX();
  int8_t dir = (t > 0.05f) ? 1 : ((t < -0.05f) ? -1 : (random(2) ? 1 : -1));
  gBodyVx += (float)dir * SHAKE_HARD_IMPULSE;
  gBodyW += (float)dir * SHAKE_HARD_ANG_IMPULSE;
  fxClear();
  soundPlay(SND_DIZZY);
  exprSet(FRAME_DIZZY, DIZZY_MS, now);
  fxSpawn(FX_LEAF, 4, 160, 100, 44, 22);
  fxSpawn(petGetStats().stage >= 3 ? FX_PETAL : FX_STAR, 3, 160, 96, 44, 18);
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet(pickLine(DIZZY_LINES, 2), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) {
    Serial.print(F("[SHAKE] hard dir=")); Serial.println(dir);
  }
}

// 轻敲 / 双击：弹跳 + 惊讶/开心表情 + 音效；双击额外掉心情奖励
static void appTap(uint32_t now, bool doubleTap, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[TAP] ignored (busy)"));
    return;
  }
  bool wasAsleep = (gMode == APP_SLEEP);
  if (wasAsleep) wakeUp(now, false);
  fxClear();
  gMode = APP_IDLE;
  gModeStartMs = now;
  if (doubleTap) {
    gBounceVy = -BOUNCE_V_DTAP;                 // 更高的一次弹跳
    gSwayVel += (random(2) ? 30.0f : -30.0f);   // 顺带给一点横向晃动
    exprSet(FRAME_GIGGLE, GIGGLE_MS, now);
    soundPlay(SND_BOING);
    fxSpawn(FX_HEART, 4, 160, 100, 46, 18);
    fxSpawn(FX_STAR, 3, 160, 110, 50, 20);
    bubbleSet(pickLine(DTAP_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
    if ((uint32_t)(now - gLastTapBonusMs) >= TAP_BONUS_COOLDOWN_MS) {
      gLastTapBonusMs = now;
      petAddMood(TAP_MOOD_BONUS, now);
      saveNow("DTAP");
    }
  } else {
    gBounceVy = -BOUNCE_V_TAP;
    gSwayVel += (random(2) ? 18.0f : -18.0f);
    exprSet(FRAME_SURPRISE, SURPRISE_MS, now);
    soundPlay(SND_TAP);
    fxSpawn(FX_SPARK, 2, 160, 96, 40, 16);
    bubbleSet(wasAsleep ? "早!" : pickLine(TAP_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
  }
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) {
    Serial.print(F("[TAP] double=")); Serial.print(doubleTap ? 1 : 0);
    Serial.print(F(" mood=")); Serial.println(petGetStats().mood);
  }
}

// 抚摸（左右来回晃着摸）：害羞表情 + 爱心 + 花瓣 + 呼噜音 + 心情奖励（带冷却）
static void appPet(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[PET] ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  fxClear();
  exprSet(FRAME_SHY, SHY_MS, now);
  soundPlay(SND_PURR);
  fxSpawn(FX_HEART, 5, 160, 96, 48, 20);
  fxSpawn(petGetStats().stage >= 3 ? FX_PETAL : FX_LEAF, 4, 160, 90, 44, 16);   // 有花掉花瓣，没花掉叶子
  bool bonus = false;
  if ((uint32_t)(now - gLastPetBonusMs) >= PET_BONUS_COOLDOWN_MS) {
    gLastPetBonusMs = now;
    petAddMood(PET_MOOD_BONUS, now);
    saveNow("PET");
    bonus = true;
  }
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet(pickLine(PET_LINES, 3), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) {
    Serial.print(F("[PET] forced=")); Serial.print(forced ? 1 : 0);
    Serial.print(F(" moodBonus=")); Serial.print(bonus ? 1 : 0);
    Serial.print(F(" mood=")); Serial.println(petGetStats().mood);
  }
}

// 翻到倒立 / 翻回：精灵整体 180° 旋转由 appRender 读取 sensorsIsFlipped() 完成，这里只做反应
static void appFlip(uint32_t now, bool flipped, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[FLIP] ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  fxClear();
  gMode = APP_IDLE;
  gModeStartMs = now;
  if (flipped) {
    exprSet(FRAME_SURPRISE, SURPRISE_MS, now);
    soundPlay(SND_FLIP);
    fxSpawn(FX_STAR, 3, 160, 100, 50, 20);
    bubbleSet(pickLine(FLIP_LINES, 2), now, BUBBLE_FAST_CHAR_MS);
  } else {
    gBounceVy = -BOUNCE_V_TAP;                 // 翻回来时弹一下
    exprSet(FRAME_GIGGLE, GIGGLE_MS, now);
    soundPlay(SND_BOING);
    fxSpawn(FX_HEART, 3, 160, 100, 44, 18);
    bubbleSet(pickLine(UNFLIP_LINES, 2), now, BUBBLE_FAST_CHAR_MS);
  }
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) {
    Serial.print(F("[FLIP] flipped=")); Serial.println(flipped ? 1 : 0);
  }
}

// 举高（失重）：植物飘起 + 上行音效 + 惊讶表情
static void appLift(uint32_t now, bool forced) {
  if (gMode != APP_IDLE && gMode != APP_SLEEP) {
    if (forced && debugOn()) Serial.println(F("[LIFT] ignored (busy)"));
    return;
  }
  if (gMode == APP_SLEEP) wakeUp(now, false);
  fxClear();
  exprSet(FRAME_SURPRISE, SURPRISE_MS, now);
  soundPlay(SND_WHOA);
  fxSpawn(FX_STAR, 4, 160, 100, 50, 24);
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet(pickLine(LIFT_LINES, 2), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) Serial.println(F("[LIFT] weightless"));
}

// 落地：失重结束后弹一下 + 水滴/火花
static void appLand(uint32_t now) {
  if (gMode != APP_IDLE) return;
  gBounceVy = -BOUNCE_V_TAP * 0.9f;
  soundPlay(SND_BOING);
  fxSpawn(FX_SPARK, 3, 160, 170, 44, 8);
  bubbleSet(pickLine(LAND_LINES, 2), now, BUBBLE_FAST_CHAR_MS);
  gNextIdleBubbleMs = now + 3500;
  if (debugOn()) Serial.println(F("[LIFT] landed"));
}

// 快进干旱时钟：用于 6 小时无正面交流衰减的真机验收
static void appFastForward(uint32_t seconds, uint32_t now) {
  if (gMode == APP_LISTENING) audioStopRecording();
  soundStop();
  uint64_t ms64 = (uint64_t)seconds * 1000ULL;
  uint32_t ms = (ms64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFUL : (uint32_t)ms64;
  const PetStats &s = petGetStats();
  uint16_t ticksBefore = s.decayTicks;
  uint8_t waterBefore = s.water;
  uint8_t moodBefore = s.mood;
  uint8_t droopBefore = petDroopLevel(now);

  petAdvanceNeglect(ms, now);
  saveNow("ADVANCE");

  uint8_t droop = petDroopLevel(now);
  if (droop >= 2) {
    fxSpawn(FX_LEAF, 5, 160, 110, 40, 25);
    fxSpawn(FX_TEAR, 2, 160, 130, 25, 15);
  }
  if (gMode != APP_UPGRADE) {
    gMode = APP_IDLE;
    gModeStartMs = now;
    if (droop >= 2 || petGetStats().water <= WATER_THIRSTY_THRESHOLD) {
      bubbleSet("好渴…给我一点夸奖吧", now, BUBBLE_CHAR_MS);
    } else if (droop >= 1) {
      bubbleSet("好久没人夸我了…", now, BUBBLE_CHAR_MS);
    } else {
      bubbleSet("今天也要开心!", now, BUBBLE_CHAR_MS);
    }
    gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS;
  }
  if (debugOn()) {
    Serial.print(F("[SIM] advance sec=")); Serial.print(seconds);
    Serial.print(F(" ticks=+")); Serial.print((uint16_t)(petGetStats().decayTicks - ticksBefore));
    Serial.print(F(" water=")); Serial.print(waterBefore); Serial.print(F("->")); Serial.print(petGetStats().water);
    Serial.print(F(" mood=")); Serial.print(moodBefore); Serial.print(F("->")); Serial.print(petGetStats().mood);
    Serial.print(F(" droop=")); Serial.print(droopBefore); Serial.print(F("->")); Serial.println(droop);
    logStatus("SIM_ADVANCE");
  }
}

// 复位到默认数值并立即存档
static void doReset(uint32_t now) {
  if (gMode == APP_LISTENING) audioStopRecording();
  soundStop();
  petResetAll(now);
  gPrevDroop = 0;
  fxClear();
  saveNow("RESET");
  gMode = APP_IDLE;
  gModeStartMs = now;
  bubbleSet("按A说说话", now, BUBBLE_CHAR_MS);
  gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS;
  soundPlay(SND_CLICK);
  if (debugOn()) logStatus("RESET");
}

// =====================================================================
// 按键（上升/下降沿 + 25ms 消抖）
// =====================================================================
static void buttonsInit() {
  pinMode(PIN_KEY_A, INPUT_PULLUP);
  pinMode(PIN_KEY_B, INPUT_PULLUP);
  pinMode(PIN_KEY_C, INPUT_PULLUP);
  pinMode(PIN_5S_PRESS, INPUT_PULLUP);
  pinMode(PIN_5S_UP, INPUT_PULLUP);
  pinMode(PIN_5S_DOWN, INPUT_PULLUP);
  pinMode(PIN_5S_LEFT, INPUT_PULLUP);
  pinMode(PIN_5S_RIGHT, INPUT_PULLUP);
  uint32_t now = millis();
  const uint8_t pins[8] = {PIN_KEY_A, PIN_KEY_B, PIN_KEY_C, PIN_5S_PRESS,
                           PIN_5S_UP, PIN_5S_DOWN, PIN_5S_LEFT, PIN_5S_RIGHT};
  ButtonState *btns[8] = {&gBtnA, &gBtnB, &gBtnC, &gBtnOk,
                          &gBtnUp, &gBtnDown, &gBtnLeft, &gBtnRight};
  for (int i = 0; i < 8; i++) {
    btns[i]->pin = pins[i];
    btns[i]->stable = HIGH;
    btns[i]->lastRaw = HIGH;
    btns[i]->lastChangeMs = now;
    btns[i]->initialized = true;
  }
}

// 检测到一次“按下”（HIGH→LOW 稳定变化）返回 true
static bool buttonClicked(ButtonState &b, uint32_t now) {
  uint8_t raw = digitalRead(b.pin);
  if (raw != b.lastRaw) {
    b.lastRaw = raw;
    b.lastChangeMs = now;
  }
  if ((uint32_t)(now - b.lastChangeMs) >= 25 && b.stable != raw) {
    b.stable = raw;
    if (b.stable == LOW) return true;
  }
  return false;
}

// =====================================================================
// 串口命令行
// =====================================================================
static void printHelp() {
  Serial.println(F("=== EmotionPlant CLI (115200 UTF-8) ==="));
  Serial.println(F("status                 - print status + KWS/fps/storage stats"));
  Serial.println(F("sim key <a|b|c|ok|up|down|left|right> - inject one virtual key press"));
  Serial.println(F("menu / app <name>      - open menu / switch app (feed|menu|calib|guide|pomo|sampler|lineage)"));
  Serial.println(F("guide reset            - clear onboard flag & reopen 4-page guide"));
  Serial.println(F("calib status | reset   - show or clear persisted voice calibration"));
  Serial.println(F("mute on | off          - toggle global buzzer mute (persisted)"));
  Serial.println(F("mimic on | off | demo  - toggle plant-speak tone mimic / run demo"));
  Serial.println(F("apps                   - print pomodoro & garden state"));
  Serial.println(F("pomo <start|pause|reset|skip|finish|distract|15|25|45|50>"));
  Serial.println(F("save                   - save stats now (SD JSON + internal flash)"));
  Serial.println(F("reset                  - reset pet stats to defaults and save"));
  Serial.println(F("stats set <stage> <growth> <pos> <neg> <water> <mood> - restore stats & save"));
  Serial.println(F("reboot                 - MCU reset (avoid on live unit; use upload for cold boot)"));
  Serial.println(F("listen                 - start 2.4s recording + offline KWS"));
  Serial.println(F("teach <0..15>          - record one personal voice template for word"));
  Serial.println(F("teach clear            - clear personal templates in RAM"));
  Serial.println(F("prosody                - print tone baseline + last prosody features"));
  Serial.println(F("prosody reset          - forget tone baseline (next sentence rebuilds it)"));
  Serial.println(F("prosody set <f0> <var> <rate> <loud> - force baseline (debug)"));
  Serial.println(F("dumpmic [step]         - dump last recording as CSV (for tools/prosody_lab.py)"));
  Serial.println(F("dumpmic auto           - auto-dump PCM (hex) after every recording (debug, blocks ~7s)"));
  Serial.println(F("sim <sentence>         - inject text through sentiment/feed path"));
  Serial.println(F("sim prosody <f0> <var> <rate> <loud> - inject synthetic tone features"));
  Serial.println(F("sim advance <seconds>  - fast-forward neglect clock (6h grace + 60s ticks)"));
  Serial.println(F("sim light <raw|auto>   - override light sensor (0=dark -> sleep in 2.5s)"));
  Serial.println(F("sim shake              - simulate gentle pot shake (+1 mood, 10s cd)"));
  Serial.println(F("sim tap / dtap / triple - simulate single / double / triple tap"));
  Serial.println(F("sim pet / sim rock     - simulate petting / cradle rocking to sleep"));
  Serial.println(F("sim spin               - simulate circular spin tornado (+2 mood)"));
  Serial.println(F("sim hardshake          - simulate a hard shake (flings the pot into the border)"));
  Serial.println(F("sim bonk <-1|1>        - give a direct body impulse toward the left/right border"));
  Serial.println(F("sim flip / unflip / flipauto - force upside-down sprite / back / auto"));
  Serial.println(F("sim lift / sim land    - force weightless float / landing bounce"));
  Serial.println(F("sim tilt <-1..1|auto>  - force tilt (sway + parallax) / restore sensor"));
  Serial.println(F("sim grav <gx> <gy>|off - inject gravity vector (verify spin/rock/fx gravity)"));
  Serial.println(F("fx dump                - print live particle positions & velocities"));
  Serial.println(F("sim axisinv            - invert tilt axis handedness (character slides the wrong way)"));
  Serial.println(F("sim tiltinv            - invert only the plant-head sway direction"));
  Serial.println(F("accel                  - print raw accel + tilt/mag/flipped/weightless"));
  Serial.println(F("sim sleep | sim wake   - force sleep / wake for Zzz test"));
  Serial.println(F("words:"));
  uint8_t wc = kwsWordCount();
  for (uint8_t i = 0; i < wc; i++) {
    Serial.print(F("  ")); Serial.print(i); Serial.print(F("=")); Serial.println(kwsWordText(i));
  }
}

// 打印菜单子功能状态（串口验收用）
static void logApps() {
  const PomoState &p = pomoGet();
  char pb[16];
  pomoFormat(pb, sizeof(pb));
  Serial.print(F("[APPS] app=")); Serial.print(appName(gApp));
  Serial.print(F(" pomoPhase=")); Serial.print((int)p.phase);
  Serial.print(F(" remain=")); Serial.print(pb);
  Serial.print(F(" preset=")); Serial.print(p.focusMin); Serial.print('/'); Serial.print(p.breakMin);
  Serial.print(F(" longBreak=")); Serial.print(p.longBreak ? 1 : 0);
  Serial.print(F(" cycle=")); Serial.print(p.cyclePos); Serial.print('/'); Serial.print(POMO_CYCLE_TARGET);
  Serial.print(F(" done=")); Serial.print(p.doneTotal);
  Serial.print(F(" totalMin=")); Serial.print(p.totalFocusMin);
  Serial.print(F(" distractMs=")); Serial.println(p.distractMs);
}

static void processCliLine(char *line, uint32_t now) {
  // 去首尾空白
  while (*line == ' ' || *line == '\t') line++;
  int len = (int)strlen(line);
  while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ' || line[len - 1] == '\t')) line[--len] = 0;
  if (len == 0) return;
  // 注意：now 必须由 loop 传入同一时间基准。如果在这里重新取 millis()，
  // 会比 loop 顶部的 now 略大，导致刚设置的 gModeStartMs 出现 (now - start) 负数下溢，
  // 反应/升级动画会被误判为“已到期”而立刻结束（真机踩坑）。

  if (!strcmp(line, "help")) { printHelp(); return; }

  // ---- 菜单 / 番茄钟 / 闹钟 / 采样室（无按键环境下的验收入口）----
  if (!strcmp(line, "menu")) { appSetApp(APPID_MENU, now); return; }
  if (!strncmp(line, "app ", 4)) {
    const char *a = line + 4;
    if (!strcmp(a, "feed")) appSetApp(APPID_FEED, now);
    else if (!strcmp(a, "menu")) appSetApp(APPID_MENU, now);
    else if (!strcmp(a, "calib")) { gCalibStep = 0; gCalibFromGuide = false; appSetApp(APPID_CALIB, now); }
    else if (!strcmp(a, "guide")) { gGuidePage = 0; gGuideFromBoot = false; appSetApp(APPID_GUIDE, now); }
    else if (!strcmp(a, "pomo")) appSetApp(APPID_POMO, now);
    else if (!strcmp(a, "sampler")) appSetApp(APPID_SAMPLER, now);
    else if (!strcmp(a, "lineage")) appSetApp(APPID_LINEAGE, now);
    else Serial.println(F("[CLI] usage: app <feed|menu|calib|guide|pomo|sampler|lineage>"));
    return;
  }
  if (!strcmp(line, "guide reset")) {
    prefsSetOnboardDone(false);
    gGuidePage = 0;
    gGuideFromBoot = true;
    appSetApp(APPID_GUIDE, now);
    Serial.println(F("[GUIDE] onboard flag cleared, opened page 1/4"));
    return;
  }
  if (!strcmp(line, "calib status")) {
    float bf0 = 0, bvar = 0, brate = 0, bloud = 0;
    uint16_t bn = 0;
    bool flashHas = prefsLoadVoiceBase(bf0, bvar, brate, bloud, bn);
    Serial.print(F("[CALIB] onboardDone=")); Serial.print(prefsOnboardDone() ? 1 : 0);
    Serial.print(F(" flashBase=")); Serial.print(flashHas ? 1 : 0);
    if (flashHas) {
      Serial.print(F(" f0=")); Serial.print(bf0, 1);
      Serial.print(F(" var=")); Serial.print(bvar, 2);
      Serial.print(F(" rate=")); Serial.print(brate, 2);
      Serial.print(F(" loud=")); Serial.print(bloud, 0);
      Serial.print(F(" n=")); Serial.print(bn);
    }
    Serial.print(F(" activeReady=")); Serial.println(prosodyBaselineReady() ? 1 : 0);
    return;
  }
  if (!strcmp(line, "calib reset")) {
    prosodyResetBaseline();
    prefsClearVoiceBase();
    gCalibStep = 0;
    gPanelSigValid = false;
    Serial.println(F("[CALIB] cleared active + Flash voice baseline"));
    return;
  }
  if (!strcmp(line, "mute on") || !strcmp(line, "mute off")) {
    bool m = !strcmp(line, "mute on");
    soundSetMuted(m);
    prefsSetSoundMuted(m);
    gPanelSigValid = false;
    gTagSigValid = false;
    Serial.print(F("[SOUND] muted=")); Serial.println(m ? 1 : 0);
    return;
  }
  if (!strcmp(line, "apps")) { logApps(); return; }

  // ---- 植物语学舌回话 / 语气回声演示 ----
  if (!strcmp(line, "mimic on") || !strcmp(line, "mimic off")) {
    bool on = !strcmp(line, "mimic on");
    gEchoAlways = on;
    prefsSetMimicEnabled(on);
    gPanelSigValid = false;
    Serial.print(F("[MIMIC] enabled=")); Serial.println(on ? 1 : 0);
    return;
  }
  if (!strcmp(line, "echo demo") || !strcmp(line, "mimic demo")) {
    // 验收用：造 1.2s「上扬疑问语调」合成人声（基频 110→220Hz，正好 +12 半音），
    // 走完整 prosodyAnalyze → prosodyMimicContour → 五声音阶学舌 + 实时张嘴同步链路。
    // 直接复用非录音期空闲的 gMicBuf（容量 19200 >= 13600），省去 27.2KB 常驻静态数组。
    if (gMode == APP_LISTENING || gMode == APP_RECOGNIZING) {
      Serial.print(F("[CLI] busy mode=")); Serial.println(modeName(gMode));
      return;
    }
    const uint32_t n = 13600;                       // 0.25s 静音 + 1.2s 语调 + 0.25s 静音
    for (uint32_t i = 0; i < n; i++) {
      int32_t j = (int32_t)i - 2000;                // 语调从第 0.25s 开始
      if (j < 0 || j >= 9600) { gMicBuf[i] = (int16_t)(random(-20, 20)); continue; }   // 静音段带一点底噪
      float t = (float)j / 8000.0f;
      float ph = 2.0f * PI * (110.0f * t + 45.83f * t * t);   // 基频线性上升的相位
      float v = 0.0f;
      for (uint8_t k = 1; k <= 6; k++) v += sinf((float)k * ph) / (float)k;   // 声带谐波
      gMicBuf[i] = (int16_t)(v * 6000.0f);
    }
    ProsodyFeat pf;
    prosodyAnalyze(gMicBuf, n, pf);
    Serial.print(F("[ECHO] demo voiced=")); Serial.print(pf.voiced);
    Serial.print(F(" f0=")); Serial.print(pf.f0Mean, 1);
    Serial.print(F(" valid=")); Serial.println(pf.valid ? 1 : 0);
    if (playMimicReply(pf, TONE_UP)) {
      enterReact(REACT_POS, "", gLastWasQuestion ? "哔哩? 你在问我吗~" : "哔哩~ 学你语气!", REACT_SHORT_MS, millis());
    } else {
      Serial.println(F("[ECHO] demo: 轮廓太短，没哼"));
    }
    return;
  }
  if (!strcmp(line, "echo always")) { gEchoAlways = true;  prefsSetMimicEnabled(true);  Serial.println(F("[ECHO] mode=always")); return; }
  if (!strcmp(line, "echo miss"))   { gEchoAlways = false; prefsSetMimicEnabled(false); Serial.println(F("[ECHO] mode=miss-only")); return; }
  if (!strcmp(line, "garden")) {
    Serial.print(F("[GARDEN] count=")); Serial.println(gardenCount());
    for (uint8_t i = 0; i < gardenCount(); i++) {
      const GardenFlower &f = gardenGet(i);
      Serial.print(F("  #")); Serial.print(i);
      Serial.print(F(" x=")); Serial.print(f.x); Serial.print(F(" y=")); Serial.print(f.y);
      Serial.print(F(" kind=")); Serial.print(f.kind); Serial.print(F(" col=")); Serial.println(f.col);
    }
    return;
  }
  if (!strncmp(line, "garden add", 10)) {
    const char *arg = line + 10;
    while (*arg == ' ') arg++;
    uint8_t col = (*arg) ? (uint8_t)atoi(arg) : (uint8_t)PAL_FL_WHITE;
    gardenAdd(col);
    rendererMarkAllDirty();
    Serial.print(F("[GARDEN] add col=")); Serial.print(col); Serial.print(F(" count=")); Serial.println(gardenCount());
    return;
  }
  if (!strcmp(line, "garden clear")) { gardenClear(); appsSave(); rendererMarkAllDirty(); Serial.println(F("[GARDEN] cleared")); return; }
  if (!strcmp(line, "lineage fake")) {
    // 验收用：写一条假的祖先记录（不动当前宠物），用来验证 NVM 读写和家谱面板
    Ancestor a;
    memset(&a, 0, sizeof(a));
    a.generation = lineageGeneration();
    a.stage = 4;
    a.growth = 25;
    a.mood = 100;
    a.positives = 25;
    a.talks = 41;
    a.favWord = 2;                                 // 「喜欢你」
    a.favCount = 7;
    copyUtf8(a.name, sizeof(a.name), "小芽");
    rSpriteSilhouette16(4, 0, a.sil);
    lineageArchive(a);
    rendererMarkAllDirty();
    Serial.print(F("[LINEAGE] fake archived gen=")); Serial.println(a.generation);
    return;
  }
  if (!strcmp(line, "lineage") || !strcmp(line, "lineage reload")) {
    if (strstr(line, "reload")) {                 // 从 NVM 重新读一遍，验证落盘没坏
      appsLoad();
      Serial.println(F("[LINEAGE] reloaded from NVM"));
    }
    Serial.print(F("[LINEAGE] gen=")); Serial.print(lineageGeneration());
    Serial.print(F(" count=")); Serial.println(lineageCount());
    for (uint8_t i = 0; i < lineageCount(); i++) {
      const Ancestor &a = lineageGet(i);
      Serial.print(F("  #")); Serial.print(i); Serial.print(F(" gen=")); Serial.print(a.generation);
      Serial.print(F(" stage=")); Serial.print(a.stage); Serial.print(F(" name=")); Serial.print(a.name);
      Serial.print(F(" fav=")); Serial.print(a.favWord == 0xFF ? "-" : kwsWordText(a.favWord));
      Serial.print(F(" x")); Serial.print(a.favCount); Serial.print(F(" talks=")); Serial.println(a.talks);
    }
    return;
  }
  if (!strncmp(line, "lineage archive", 15)) {
    archiveCurrentPlant(strstr(line, "dry") != nullptr, now);   // 加 dry = 演练，不落盘不重置
    return;
  }
  if (!strcmp(line, "lineage clear")) { lineageClear(); appsSave(); rendererMarkAllDirty(); Serial.println(F("[LINEAGE] cleared")); return; }
  if (!strcmp(line, "eco on"))  { gLastInteractMs = now - ECO_IDLE_MS; Serial.println(F("[ECO] force enter")); return; }
  if (!strcmp(line, "eco off")) { noteInteract(now); Serial.println(F("[ECO] force exit")); return; }
  if (!strcmp(line, "look auto")) { gLookOverride = false; Serial.println(F("[CLI] look auto")); return; }
  if (!strncmp(line, "look ", 5)) {
    float sat = 1.0f, warm = 0.0f, dim = 0.0f;
    if (sscanf(line + 5, "%f %f %f", &sat, &warm, &dim) == 3) {
      gLookOvSat = sat; gLookOvWarm = warm; gLookOvDim = dim; gLookOverride = true;
      Serial.print(F("[CLI] look override sat=")); Serial.print(sat); Serial.print(F(" warm=")); Serial.print(warm);
      Serial.print(F(" dim=")); Serial.println(dim);
    } else {
      Serial.println(F("[CLI] usage: look <sat> <warm> <dim> | look auto"));
    }
    return;
  }
  if (!strncmp(line, "spell ", 6)) {                // 直接试一句咒语（跳过识别）
    Serial.print(F("[SPELL] try=")); Serial.println(line + 6);
    if (!castSpell(line + 6, now)) Serial.println(F("[SPELL] no match"));
    return;
  }
  if (!strncmp(line, "pomo", 4)) {
    const char *arg = line + 4;
    while (*arg == ' ') arg++;
    if (!strcmp(arg, "start") || !strcmp(arg, "pause")) pomoToggle(now);
    else if (!strcmp(arg, "reset")) pomoReset();
    else if (!strcmp(arg, "skip")) pomoSkipBreak();
    else if (!strcmp(arg, "finish")) pomoSkipToEnd();    // 把当前阶段快进到结束（验收用）
    else if (!strcmp(arg, "distract")) pomoDistract(now);
    else if (pomoSetFocusMin((uint8_t)atoi(arg))) { /* 15/25/45/50 */ }
    else {
      Serial.println(F("[CLI] usage: pomo <start|pause|reset|skip|finish|distract|15|25|45|50>"));
      return;
    }
    gPanelSigValid = false;
    gTagSigValid = false;
    logApps();
    return;
  }
  if (!strcmp(line, "status")) { logStatus("CMD"); return; }
  if (!strcmp(line, "save")) { saveNow("CMD"); logStatus("CMD_SAVE"); return; }
  if (!strcmp(line, "reset")) { doReset(now); return; }
  if (!strncmp(line, "stats set ", 10)) {
    // 存档恢复命令：stats set <stage> <growth> <pos> <neg> <water> <mood>
    // 例：stats set 4 25 25 16 100 100（恢复开花满级存档并立刻落盘）
    int stg = 0, gr = 0, pos = 0, neg = 0, wat = 0, md = 0;
    if (sscanf(line + 10, "%d %d %d %d %d %d", &stg, &gr, &pos, &neg, &wat, &md) != 6) {
      Serial.println(F("[CLI] usage: stats set <stage> <growth> <pos> <neg> <water> <mood>"));
      return;
    }
    if (stg < 0) stg = 0; else if (stg >= STAGE_COUNT) stg = STAGE_COUNT - 1;
    if (gr < 0) gr = 0; else if (gr > GROWTH_MAX) gr = GROWTH_MAX;
    if (pos < 0) pos = 0; else if (pos > 65535) pos = 65535;
    if (neg < 0) neg = 0; else if (neg > 65535) neg = 65535;
    if (wat < 0) wat = 0; else if (wat > WATER_MAX) wat = WATER_MAX;
    if (md < 0) md = 0; else if (md > MOOD_MAX) md = MOOD_MAX;
    PetStats s = petGetStats();
    s.stage = (uint8_t)stg;
    s.growth = (uint8_t)gr;
    s.positives = (uint16_t)pos;
    s.negatives = (uint16_t)neg;
    s.water = (uint8_t)wat;
    s.mood = (uint8_t)md;
    s.neglectMs = 0;
    s.decayTicks = 0;
    s.lastPositiveUptimeS = now / 1000UL;
    petSetStats(s);   // 内部按 growth 校正 stage，保持一致性
    if (petGetStats().stage != (uint8_t)stg) {
      Serial.print(F("[STATS] note: stage aligned to growth -> "));
      Serial.println(petGetStats().stage);
    }
    saveNow("STATS_SET");
    gHudSigValid = false;
    gTagSigValid = false;
    rendererMarkAllDirty();
    logStatus("STATS_SET");
    return;
  }
  if (!strcmp(line, "reboot")) {
    Serial.println(F("[SYS] reboot requested"));
    Serial.flush();
    delay(60);
    NVIC_SystemReset();  // 软复位：验证内部 Flash 存档掉电恢复（等效重新上电）
    return;
  }
  if (!strcmp(line, "listen")) {
    if (gMode == APP_IDLE) {
      startListening(LISTEN_FEED, now);
    } else if (gMode == APP_SLEEP) {
      wakeUp(now, false);
      startListening(LISTEN_FEED, now);
    } else {
      Serial.print(F("[CLI] busy mode=")); Serial.println(modeName(gMode));
    }
    return;
  }
  if (!strcmp(line, "dumpmic auto")) {
    gAutoDump = !gAutoDump;
    Serial.print(F("[DUMP] auto=")); Serial.println(gAutoDump ? 1 : 0);
    return;
  }
  if (!strncmp(line, "dumpmic", 7)) {
    // 调试指令：把最近一次录音的 gMicBuf 以文本导出（每 step 个样本取 1 个），
    // 用于离线分析麦克风采样质量 / 采样率 / VAD 阈值，正常使用不需要。
    int step = 2;
    if (line[7] == ' ') step = atoi(line + 8);
    if (step < 1) step = 1;
    if (step > 64) step = 64;
    uint32_t n = gMicCount;
    Serial.print(F("[DUMPMIC] total=")); Serial.print(n);
    Serial.print(F(" step=")); Serial.println(step);
    int col = 0;
    for (uint32_t i = 0; i < n; i += (uint32_t)step) {
      Serial.print(gMicBuf[i]);
      if (i + (uint32_t)step < n) Serial.print(',');
      if (++col >= 48) { Serial.println(); col = 0; }
    }
    Serial.println();
    Serial.println(F("[DUMPMIC] end"));
    return;
  }
  if (!strcmp(line, "prosody")) {
    float bF0, bVar, bRate, bLoud;
    prosodyGetBaseline(bF0, bVar, bRate, bLoud);
    Serial.print(F("[PROS] baseline ready=")); Serial.print(prosodyBaselineReady() ? 1 : 0);
    Serial.print(F(" n=")); Serial.print(prosodyBaselineCount());
    Serial.print(F(" f0=")); Serial.print(bF0, 1);
    Serial.print(F(" var=")); Serial.print(bVar, 2);
    Serial.print(F(" rate=")); Serial.print(bRate, 2);
    Serial.print(F(" loud=")); Serial.println(bLoud, 0);
    if (gProsodyHas) logProsody(gLastProsody, gLastTone, prosodyToneKind(gLastProsody, gLastTone));
    return;
  }
  if (!strcmp(line, "prosody reset")) {
    prosodyResetBaseline();
    Serial.println(F("[PROS] baseline reset"));
    return;
  }
  if (!strncmp(line, "prosody set ", 12)) {
    float a, b, c, d;
    if (sscanf(line + 12, "%f %f %f %f", &a, &b, &c, &d) == 4) {
      prosodySetBaseline(a, b, c, d);
      Serial.println(F("[PROS] baseline set"));
    } else {
      Serial.println(F("[CLI] usage: prosody set <f0> <var> <rate> <loud>"));
    }
    return;
  }
  if (!strcmp(line, "teach clear")) {
    kwsClearUserTemplates();
    kwsSaveUserTemplates();      // 同步清掉 Flash 里的存档
    Serial.println(F("[TEACH] cleared user templates"));
    return;
  }
  if (!strncmp(line, "teach ", 6)) {
    if (gMode == APP_LISTENING || gMode == APP_RECOGNIZING || gMode == APP_UPGRADE) {
      Serial.print(F("[CLI] busy mode=")); Serial.println(modeName(gMode));
      return;
    }
    int id = atoi(line + 6);
    if (id < 0 || id >= (int)kwsWordCount()) {
      Serial.println(F("[CLI] usage: teach <0..15>"));
      return;
    }
    if (gMode == APP_SLEEP) wakeUp(now, false);
    gTeachWord = (int8_t)id;
    startListening(LISTEN_TEACH, now);
    return;
  }
  if (!strncmp(line, "sim prosody ", 12)) {
    // 调试指令：注入一组合成韵律特征，走完整判定链路（不需要真人说话）
    // 用法：先 prosody set <f0> <var> <rate> <loud> 设定基线，再 sim prosody <f0> <var> <rate> <loud>
    float f0, var, rate, loud;
    if (sscanf(line + 12, "%f %f %f %f", &f0, &var, &rate, &loud) != 4) {
      Serial.println(F("[CLI] usage: sim prosody <f0> <var> <rate> <loud>"));
      return;
    }
    ProsodyFeat pf;
    memset(&pf, 0, sizeof(pf));
    pf.valid = true;
    pf.f0Mean = f0; pf.f0Range = var; pf.rate = rate; pf.rmsMean = loud;
    pf.pauseRatio = 0.10f;
    KwsResult res;
    memset(&res, 0, sizeof(res));
    res.status = KWS_UNKNOWN;          // 模拟「词没听懂」
    res.wordId = 0xFF;
    res.nearWordId = 0xFF;
    res.top3Word[0] = res.top3Word[1] = res.top3Word[2] = 0xFF;
    gProsodyHadBaseline = prosodyBaselineReady();
    float tone = prosodyValence(pf);
    ToneKind kind = prosodyToneKind(pf, tone);
    gLastProsody = pf; gLastTone = tone; gProsodyHas = true;
    logProsody(pf, tone, kind);
    handleSpeech(res, pf, tone, kind, now);
    return;
  }
  if (!strncmp(line, "sim advance ", 12)) {
    unsigned long sec = strtoul(line + 12, nullptr, 10);
    appFastForward((uint32_t)sec, now);
    return;
  }
  if (!strncmp(line, "sim light ", 10)) {
    const char *arg = line + 10;
    if (!strcmp(arg, "auto")) {
      sensorsClearLightOverride();
      Serial.println(F("[SIM] light auto"));
    } else {
      int v = atoi(arg);
      sensorsSetLightOverride(v);
      Serial.print(F("[SIM] light override=")); Serial.println(v);
    }
    return;
  }
  if (!strcmp(line, "sim shake")) { appShake(now, true); return; }
  if (!strcmp(line, "sim hardshake")) { appHardShake(now, true); return; }
  if (!strncmp(line, "sim bonk", 8)) {            // 直接给一个撞边框的冲量（-1 左 / +1 右）
    int dir = atoi(line + 8);
    if (dir == 0) dir = 1;
    gBodyVx = (float)((dir > 0) ? 1 : -1) * SHAKE_HARD_IMPULSE;
    gBodyW = (float)((dir > 0) ? 1 : -1) * SHAKE_HARD_ANG_IMPULSE;
    Serial.print(F("[SIM] bonk impulse dir=")); Serial.println(dir);
    return;
  }
  if (!strcmp(line, "sim cancelhold")) {     // 验收：让下一次识别在结束时判定为「C 键按着」
    gSimCancelHeld = true;
    Serial.println(F("[SIM] cancelhold armed (next recognize only)"));
    return;
  }
  if (!strncmp(line, "sim key ", 8)) {       // 注入一次虚拟按键（a/b/c/ok/up/down/left/right）
    const char *k = line + 8;
    while (*k == ' ') k++;
    if (!strcmp(k, "a")) gVirtualKey = 'a';
    else if (!strcmp(k, "b")) gVirtualKey = 'b';
    else if (!strcmp(k, "c")) gVirtualKey = 'c';
    else if (!strcmp(k, "ok")) gVirtualKey = 'o';
    else if (!strcmp(k, "up")) gVirtualKey = 'u';
    else if (!strcmp(k, "down")) gVirtualKey = 'd';
    else if (!strcmp(k, "left")) gVirtualKey = 'l';
    else if (!strcmp(k, "right")) gVirtualKey = 'r';
    else { Serial.println(F("[CLI] usage: sim key <a|b|c|ok|up|down|left|right>")); return; }
    Serial.print(F("[SIM] key=")); Serial.println(k);
    return;
  }
  if (!strcmp(line, "sim tap")) { appTap(now, false, true); return; }
  if (!strcmp(line, "sim dtap")) { appTap(now, true, true); return; }
  if (!strcmp(line, "sim pet")) { appPet(now, true); return; }
  if (!strcmp(line, "sim flip")) { sensorsSetFlipOverride(1); appFlip(now, true, true); return; }
  if (!strcmp(line, "sim unflip")) { sensorsSetFlipOverride(0); appFlip(now, false, true); return; }
  if (!strcmp(line, "sim flipauto")) { sensorsSetFlipOverride(-1); Serial.println(F("[SIM] flip auto")); return; }
  if (!strcmp(line, "sim lift")) { sensorsSetWeightlessOverride(true); appLift(now, true); return; }
  if (!strcmp(line, "sim land")) { sensorsSetWeightlessOverride(false); return; }   // 落地由 loop 检测失重结束触发
  if (!strncmp(line, "sim grav ", 9)) {       // 注入重力向量（g），用来在没有实体动作时验证画圈/摇篮判定
    const char *arg = line + 9;
    while (*arg == ' ') arg++;
    if (!strcmp(arg, "off")) {
      sensorsClearGravOverride();
      Serial.println(F("[SIM] grav off"));
      return;
    }
    float gx = 0.0f, gy = 0.0f;
    if (sscanf(arg, "%f %f", &gx, &gy) == 2) {
      sensorsSetGravOverride(gx, gy);
      Serial.print(F("[SIM] grav gx=")); Serial.print(gx, 2);
      Serial.print(F(" gy=")); Serial.println(gy, 2);
    } else {
      Serial.println(F("[CLI] usage: sim grav <gx> <gy> | sim grav off"));
    }
    return;
  }
  if (!strcmp(line, "fx dump")) { fxDump(); return; }   // 验收用：打印粒子坐标（验证粒子重力场）
  if (!strcmp(line, "fb diag"))   { rendererDiag(); return; }              // 验收用：诊断黑屏（状态 + 非黑像素统计）
  if (!strcmp(line, "fb red"))    { rendererSetHold(true); rendererTestFill(0xF800); return; }   // 验收用：冻结画面并整屏填红
  if (!strcmp(line, "fb resume")) { rendererSetHold(false); rendererMarkAllDirty(); Serial.println(F("[DIAG] resume")); return; }   // 验收用：恢复常规渲染
  if (!strcmp(line, "fb reinit")) { rendererReinit(); return; }           // 验收用：重新初始化屏幕并填红
  if (!strcmp(line, "fb white"))  { rendererTestFill(0xFFFF); return; }    // 验收用：整屏填白
  if (!strcmp(line, "fb black"))  { rendererTestFill(0x0000); return; }    // 验收用：整屏填黑
  if (!strncmp(line, "sim tilt ", 9)) {       // 强制倾斜量（-1..1），用于验证摆动方向与幅度
    const char *arg = line + 9;
    if (!strcmp(arg, "auto")) {               // 恢复真实读数
      sensorsSetTiltOverride(-9.0f);
      Serial.println(F("[SIM] tilt auto"));
      return;
    }
    float v = atof(arg);
    sensorsSetTiltOverride(v);
    Serial.print(F("[SIM] tilt override=")); Serial.println(v, 2);
    return;
  }
  if (!strcmp(line, "sim axisinv")) {          // 翻转倾斜轴手性：实机方向反了时用，不用重新烧录
    float sg = sensorsInvertAxisSign();
    Serial.print(F("[SIM] axis sign=")); Serial.println(sg > 0 ? 1 : -1);
    return;
  }
  if (!strcmp(line, "sim tiltinv")) {          // 只反转「植物头」的摆动方向（不动整体滑动/倾斜）
    TILT_SWAY_SIGN_RUNTIME = -TILT_SWAY_SIGN_RUNTIME;
    Serial.print(F("[SIM] tilt sign=")); Serial.println(TILT_SWAY_SIGN_RUNTIME > 0 ? 1 : -1);
    return;
  }
  if (!strcmp(line, "accel")) {                // 打印原始三轴与派生量，核对安装方向
    int16_t ax, ay, az;
    sensorsAccelRaw(&ax, &ay, &az);
    Serial.print(F("[ACCEL] raw=(")); Serial.print(ax); Serial.print(F(","));
    Serial.print(ay); Serial.print(F(",")); Serial.print(az);
    Serial.print(F(") mag=")); Serial.print(sensorsAccelMag(), 2);
    Serial.print(F(" tiltX=")); Serial.print(sensorsTiltX(), 2);
    Serial.print(F(" tiltY=")); Serial.print(sensorsTiltY(), 2);
    Serial.print(F(" flipped=")); Serial.print(sensorsIsFlipped() ? 1 : 0);
    Serial.print(F(" weightless=")); Serial.println(sensorsIsWeightless() ? 1 : 0);
    return;
  }
  if (!strncmp(line, "sim mode", 8)) {
    const char *m = line + 8;
    while (*m == ' ') m++;
    if (!strcmp(m, "day")) gWorldOverride = 1;
    else if (!strcmp(m, "night")) gWorldOverride = 2;
    else gWorldOverride = 0;
    if (debugOn()) { Serial.print(F("[SIM] mode=")); Serial.println(m); }
    return;
  }
  if (!strcmp(line, "sim spin"))   { appSpin(now, true); return; }      // 验收用：直接触发画圈旋风
  if (!strcmp(line, "sim rock"))   { appRock(now, true); return; }      // 验收用：直接触发摇篮哄睡
  if (!strcmp(line, "sim triple")) { appTripleTap(now, true); return; } // 验收用：直接触发三连击
  if (!strcmp(line, "sim sleep")) { enterSleep(now); return; }
  if (!strcmp(line, "sim wake")) { if (gMode == APP_SLEEP) wakeUp(now, true); return; }
  if (!strncmp(line, "sim ", 4)) {
    const char *text = line + 4;
    if (*text) injectSentence(text, now);
    else Serial.println(F("[CLI] usage: sim <sentence>"));
    return;
  }
  Serial.print(F("[CLI] unknown: ")); Serial.println(line);
}

static void handleSerial(uint32_t now) {
  while (Serial.available() > 0) {
    int c = Serial.read();
    if (c < 0) break;
    if (c == '\r') continue;
    if (c == '\n') {
      if (gCliLen > 0) {
        gCliBuf[gCliLen] = 0;
        processCliLine(gCliBuf, now);
        gCliLen = 0;
      }
    } else if (gCliLen < sizeof(gCliBuf) - 1) {
      gCliBuf[gCliLen++] = (char)c;
    }
  }
}

// =====================================================================
// 渲染：布局 320×240（顶栏 / 主精灵 / 气泡）
// =====================================================================
// 场景绘制回调：渲染器在每个重合成块里调用（背景已填好），所有图元自动裁剪到当前块。
// 绘制顺序：氛围 → 地面阴影 → 植物 → 粒子 → HUD → 标签/音量条 → 气泡 → 文字。

// =====================================================================
// 菜单 / 番茄钟 / 闹钟 / 声音采样室
// ---------------------------------------------------------------------
// 布局：功能面板固定为左侧卡片（逻辑 76×54），植物让到右侧继续卖萌，
//       顶栏 HUD 与底部气泡照常显示，所以「宠物」始终在场。
// 交互：A/摇杆按下=确认  B=功能键  C=返回菜单  摇杆上下左右=选择/调节
// =====================================================================
#define PANEL_X 4
#define PANEL_Y 37                     // 顶栏第二行标签(25..36)之下、气泡(96)之上
#define PANEL_W 76
#define PANEL_H 58
#define PANEL_PLANT_X 90                 // 面板打开时植物左上角 x（逻辑像素）
#define PANEL_SX (PANEL_X * 2)           // 以下为屏幕坐标（1 逻辑像素 = 2 屏幕像素）
#define PANEL_SY (PANEL_Y * 2)
#define PANEL_SW (PANEL_W * 2)
#define PANEL_SH (PANEL_H * 2)
#define PANEL_TEXT_X (PANEL_SX + 8)      // 面板内文字左边距
#define PANEL_TITLE_Y (PANEL_SY + 4)     // 标题行（16px 中文字）
#define PANEL_ROW_Y0 (PANEL_SY + 24)     // 菜单第 0 行
#define PANEL_ROW_DY 18                  // 行距（屏幕像素）
#define PANEL_HINT_Y (PANEL_SY + PANEL_SH - 18)  // 底部按键提示（16px 高，留 2px 下边距）
#define PANEL_MIX_DY 4                   // 中英混排行：ASCII 下移 4px 与汉字视觉居中

static const char *appName(AppId a) {
  switch (a) {
    case APPID_FEED:    return "FEED";
    case APPID_MENU:    return "MENU";
    case APPID_CALIB:   return "CALIB";
    case APPID_GUIDE:   return "GUIDE";
    case APPID_POMO:    return "POMO";
    case APPID_LINEAGE: return "LINEAGE";
    default:            return "SAMPLER";
  }
}

// 根据新手引导页码同步底部气泡解说
static void guideUpdateBubble(uint8_t page, uint32_t now) {
  switch (page) {
    case 0: bubbleSet("欢迎! 先花10秒认识我", now, 0); break;
    case 1: bubbleSet("按A说话 再按C可随时取消", now, 0); break;
    case 2: bubbleSet("摸摸头和画圈都有惊喜!", now, 0); break;
    default: bubbleSet("按A开始校准 也可去菜单重校", now, 0); break;
  }
}

// 切换当前功能：植物让位/回位 + 整屏重画一次
static void appSetApp(AppId app, uint32_t now) {
  if (app == gApp) return;
  gApp = app;
  gPlantBaseX = (app == APPID_FEED) ? (int16_t)UI_PLANT_X : (int16_t)PANEL_PLANT_X;
  gPanelSigValid = false;
  if (app == APPID_GUIDE) {
    guideUpdateBubble(gGuidePage, now);
  } else if (app == APPID_CALIB) {
    bubbleSet(prosodyBaselineReady() ? "按A重新校准 B可重置" : "按A平淡说两句完成校准", now, 0);
  }
  rendererMarkAllDirty();
  soundPlay(SND_CLICK);
  if (debugOn()) {
    Serial.print(F("[APP] -> ")); Serial.println(appName(app));
  }
}

// 面板标题行：左标题 + 右侧小字状态 + 一条分隔线
static void panelTitle(const char *title, const char *right) {
  rText(title, PANEL_TEXT_X, PANEL_TITLE_Y, 1, PAL_TEXT);
  if (right && right[0]) {
    int16_t w = rTextWidth(right, 1);
    rText(right, (int16_t)(PANEL_SX + PANEL_SW - 8 - w), PANEL_TITLE_Y, 1, PAL_TEXT_DIM);
  }
  rRectL((int16_t)(PANEL_X + 3), (int16_t)(PANEL_Y + 11), (int16_t)(PANEL_W - 6), 1, PAL_HUD_BORDER);
}

// 像素键帽提示组件：绘制微型 [A]/[B]/[C] 复古圆角键帽 + 中文说明，返回右边缘屏幕 x 坐标
static int16_t rKeyHint(int16_t sx, int16_t sy, char key, const char *label) {
  int16_t lx = (int16_t)(sx / 2);
  int16_t ly = (int16_t)((sy + 2) / 2);
  rRectL(lx, ly, 5, 6, PAL_HUD_BORDER);                             // 浅色键帽（夜晚纯白）
  rRectL((int16_t)(lx + 1), (int16_t)(ly + 5), 3, 1, PAL_TEXT_DIM); // 底边微立体影
  char ks[2] = {key, 0};
  rText(ks, (int16_t)(lx * 2 + 2), (int16_t)(ly * 2 + 2), 1, PAL_OUTLINE); // 深色键名（夜晚黑字）
  return rText(label, (int16_t)(lx * 2 + 12), sy, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
}

// ---- 滚动菜单（最多显示 MENU_VISIBLE_ROWS=5 行 + 右侧 2px 滚动条）----
static void panelMenu() {
  // 去掉离线不准的假时钟，右上角改为真实成就（累计番茄数 / 当前代数）
  char right[16];
  if (pomoGet().doneTotal > 0) snprintf(right, sizeof(right), "x%u", (unsigned)pomoGet().doneTotal);
  else snprintf(right, sizeof(right), "第%u代", (unsigned)lineageGeneration());
  panelTitle("植物菜单", right);
  if (gMenuCursor < gMenuScroll) gMenuScroll = gMenuCursor;
  if (gMenuCursor >= (uint8_t)(gMenuScroll + MENU_VISIBLE_ROWS)) {
    gMenuScroll = (uint8_t)(gMenuCursor - MENU_VISIBLE_ROWS + 1);
  }
  uint8_t rows = (MENU_ITEM_COUNT < MENU_VISIBLE_ROWS) ? MENU_ITEM_COUNT : MENU_VISIBLE_ROWS;
  for (uint8_t r = 0; r < rows; r++) {
    uint8_t idx = (uint8_t)(gMenuScroll + r);
    int16_t y = (int16_t)(PANEL_ROW_Y0 + r * PANEL_ROW_DY);
    if (idx == gMenuCursor) {            // 光标行高亮 + 指示符
      rRectL((int16_t)(PANEL_X + 2), (int16_t)(PANEL_Y + 11 + r * 9),
             (int16_t)(PANEL_W - 7), 9, PAL_HUD_BG_HI);
      rText(">", PANEL_TEXT_X, (int16_t)(y + 4), 1, PAL_METER_YELLOW);
    }
    const char *name = (idx == 5) ? (gEchoAlways ? "学舌:开" : "学舌:关")
                     : (idx == 6) ? (soundIsMuted() ? "声音:关" : "声音:开")
                     : MENU_NAMES[idx];
    rText(name, (int16_t)(PANEL_TEXT_X + 10), y, 1, PAL_TEXT);
  }
  // 右侧迷你滚动条（菜单项超过可见行数时显示）
  if (MENU_ITEM_COUNT > MENU_VISIBLE_ROWS) {
    int16_t tx = (int16_t)(PANEL_X + PANEL_W - 4);
    int16_t ty = (int16_t)(PANEL_Y + 13);
    int16_t th = 42;
    rRectL(tx, ty, 2, th, PAL_GAUGE_SLOT);
    int16_t thumbH = (int16_t)(th * MENU_VISIBLE_ROWS / MENU_ITEM_COUNT);
    if (thumbH < 6) thumbH = 6;
    int16_t maxOff = (int16_t)(MENU_ITEM_COUNT - MENU_VISIBLE_ROWS);
    int16_t thumbY = (int16_t)(ty + (th - thumbH) * gMenuScroll / maxOff);
    rRectL(tx, thumbY, 2, thumbH, PAL_HUD_BORDER);
  }
}

// ---- 新手图文引导（4 页卡片，复用现有像素图标与 rRectL 零额外图片开销）----
static void panelGuide(uint32_t now) {
  char pg[8];
  snprintf(pg, sizeof(pg), "%u/%u", (unsigned)(gGuidePage + 1), (unsigned)GUIDE_PAGE_COUNT);
  const char *titles[GUIDE_PAGE_COUNT] = {"新手引导", "声音喂养", "体感互动", "声音校准"};
  panelTitle(titles[gGuidePage], pg);

  // 上半部插画区（逻辑 y = PANEL_Y + 13 .. PANEL_Y + 26，高 13 逻辑像素 = 26 屏幕像素）
  int16_t ix = (int16_t)(PANEL_X + 6);
  int16_t iy = (int16_t)(PANEL_Y + 13);
  bool pulse = ((now / 450) & 1) != 0;
  if (gGuidePage == 0) {
    // 图示：水滴 + 箭头 → 种子/开花 + 爱心（直观表达「夸奖=浇水长大」）
    rAsset(ASSET_HUD_DROP, (int16_t)(ix + 4), (int16_t)(iy + 3));
    rRectL((int16_t)(ix + 16), (int16_t)(iy + 6), 8, 2, PAL_METER_YELLOW);
    rRectL((int16_t)(ix + 22), (int16_t)(iy + 5), 2, 4, PAL_METER_YELLOW);
    rAsset(pulse ? ASSET_STAGE4 : ASSET_STAGE1, (int16_t)(ix + 28), (int16_t)(iy - 1));
    rAsset(ASSET_FX_HEART, (int16_t)(ix + 48), (int16_t)(iy + 2));
    rText("夸我=浇水长大", PANEL_TEXT_X, (int16_t)(PANEL_SY + 56), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("A说话 C开菜单", PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "继续");
    rKeyHint((int16_t)(nx + 4), PANEL_HINT_Y, 'C', "跳");
  } else if (gGuidePage == 1) {
    // 图示：像素麦克风 + 动态声波 + 音符 + 爱心
    rRectL((int16_t)(ix + 6), (int16_t)(iy + 1), 6, 7, PAL_TEXT);          // 麦头
    rRectL((int16_t)(ix + 7), (int16_t)(iy + 2), 4, 5, PAL_HUD_BG_HI);
    rRectL((int16_t)(ix + 8), (int16_t)(iy + 8), 2, 3, PAL_TEXT);          // 麦杆
    rRectL((int16_t)(ix + 5), (int16_t)(iy + 11), 8, 1, PAL_TEXT);         // 底座
    rRectL((int16_t)(ix + 16), (int16_t)(iy + 5), 2, 4, PAL_METER_GREEN);  // 声波 1
    rRectL((int16_t)(ix + 20), (int16_t)(iy + (pulse ? 3 : 4)), 2, pulse ? 8 : 6, PAL_METER_GREEN);
    rRectL((int16_t)(ix + 24), (int16_t)(iy + (pulse ? 2 : 5)), 2, pulse ? 10 : 4, PAL_METER_YELLOW);
    rAsset(ASSET_FX_NOTE, (int16_t)(ix + 34), (int16_t)(iy + 2));
    rAsset(ASSET_FX_HEART, (int16_t)(ix + 48), (int16_t)(iy + 3));
    rText("开心夸奖会长大", PANEL_TEXT_X, (int16_t)(PANEL_SY + 56), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("平淡说话不扣分", PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "继续");
    rText(" 左右翻", nx, PANEL_HINT_Y, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  } else if (gGuidePage == 2) {
    // 图示：左右摇摆箭头 + 星星 + 月亮 + Zzz
    rRectL((int16_t)(ix + 4), (int16_t)(iy + 6), 10, 2, PAL_GAUGE_WATER);
    rRectL((int16_t)(ix + 4), (int16_t)(iy + 5), 2, 4, PAL_GAUGE_WATER);
    rRectL((int16_t)(ix + 12), (int16_t)(iy + 5), 2, 4, PAL_GAUGE_WATER);
    rAsset(ASSET_FX_STAR, (int16_t)(ix + 20), (int16_t)(iy + 2));
    rAsset(ASSET_HUD_MOON, (int16_t)(ix + 34), (int16_t)(iy + 2));
    rAsset(ASSET_FX_ZZZ, (int16_t)(ix + 48), (int16_t)(iy + (pulse ? 1 : 3)));
    rText("轻敲 摇晃 可翻转", PANEL_TEXT_X, (int16_t)(PANEL_SY + 56), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("慢摇哄睡 暗处睡", PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "继续");
    rText(" 左右翻", nx, PANEL_HINT_Y, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  } else {
    // 图示：两步声纹校准胶囊 + 实时音量小格 + 闪光星
    rRectL((int16_t)(ix + 2), (int16_t)(iy + 3), 14, 7, PAL_METER_GREEN);
    rRectL((int16_t)(ix + 18), (int16_t)(iy + 6), 5, 1, PAL_TEXT_DIM);
    rRectL((int16_t)(ix + 25), (int16_t)(iy + 3), 14, 7, PAL_METER_YELLOW);
    uint8_t mini = (uint8_t)((gCalibLevel + 5) / 6);   // 0..4 格动态音量预览
    for (uint8_t k = 0; k < 4; k++) {
      rRectL((int16_t)(ix + 44 + k * 4), (int16_t)(iy + 8 - k), 3, (int16_t)(2 + k),
             (k < mini) ? PAL_METER_GREEN : PAL_GAUGE_SLOT);
    }
    rText("先记住平时声音", PANEL_TEXT_X, (int16_t)(PANEL_SY + 56), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("平淡说两句即可", PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "校准");
    rKeyHint((int16_t)(nx + 4), PANEL_HINT_Y, 'C', "跳");
  }

  // 右下角 4 个页码圆点
  for (uint8_t p = 0; p < GUIDE_PAGE_COUNT; p++) {
    rRectL((int16_t)(PANEL_X + PANEL_W - 18 + p * 4), (int16_t)(PANEL_Y + PANEL_H - 5), 2, 2,
           (p == gGuidePage) ? PAL_METER_YELLOW : PAL_GAUGE_SLOT);
  }
}

// ---- 声音校准面板（菜单专属入口：2 句平淡朗读 + 实时音量条 + 掉电保存）----
static void panelCalib(uint32_t now) {
  (void)now;
  char right[12];
  if (gCalibStep > 0 && gCalibStep < CALIB_SENTENCES) {
    snprintf(right, sizeof(right), "%u/%u", (unsigned)gCalibStep, (unsigned)CALIB_SENTENCES);
  } else {
    snprintf(right, sizeof(right), "%s", prosodyBaselineReady() ? "已校" : "未校");
  }
  panelTitle("声音校准", right);

  // 1) 12 段实时音量条（帮助用户确认离麦克风距离合适、没有削波）
  uint8_t lit = (uint8_t)((gCalibLevel + 1) / 2);
  for (uint8_t i = 0; i < 12; i++) {
    uint8_t col = (i < 8) ? PAL_METER_GREEN : ((i < 11) ? PAL_METER_YELLOW : PAL_METER_RED);
    rRectL((int16_t)(PANEL_X + 6 + i * 5), (int16_t)(PANEL_Y + 14), 4, 4, (i < lit) ? col : PAL_GAUGE_SLOT);
  }

  // 2) 两步进度条（每录完 1 句变绿）
  for (uint8_t s = 0; s < CALIB_SENTENCES; s++) {
    uint8_t col = (s < gCalibStep) ? PAL_METER_GREEN
                : ((s == gCalibStep && gMode == APP_LISTENING) ? PAL_METER_YELLOW : PAL_GAUGE_SLOT);
    rRectL((int16_t)(PANEL_X + 6 + s * 32), (int16_t)(PANEL_Y + 21), 28, 2, col);
  }

  // 3) 引导文案与当前基线信息
  char line[32];
  if (gMode == APP_LISTENING && gListenPurpose == LISTEN_CALIB) {
    rText("正在听…", PANEL_TEXT_X, (int16_t)(PANEL_SY + 48), 1, PAL_METER_GREEN, PANEL_MIX_DY);
    rText("保持平淡语气", PANEL_TEXT_X, (int16_t)(PANEL_SY + 68), 1, PAL_TEXT, PANEL_MIX_DY);
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "结束");
    rKeyHint((int16_t)(nx + 6), PANEL_HINT_Y, 'C', "取消");
    return;
  }

  if (gCalibStep >= CALIB_SENTENCES) {
    float bf0 = 0, bvar = 0, brate = 0, bloud = 0;
    prosodyGetBaseline(bf0, bvar, brate, bloud);
    rText("校准完成!", PANEL_TEXT_X, (int16_t)(PANEL_SY + 48), 1, PAL_METER_GREEN, PANEL_MIX_DY);
    snprintf(line, sizeof(line), "音高 %dHz 已存", (int)(bf0 + 0.5f));
    rText(line, PANEL_TEXT_X, (int16_t)(PANEL_SY + 68), 1, PAL_TEXT, PANEL_MIX_DY);
  } else if (gCalibStep == 1) {
    rText("第2句 平淡读:", PANEL_TEXT_X, (int16_t)(PANEL_SY + 48), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("「今天天气不错」", PANEL_TEXT_X, (int16_t)(PANEL_SY + 68), 1, PAL_METER_YELLOW, PANEL_MIX_DY);
  } else if (prosodyBaselineReady() && !gCalibFromGuide) {
    float bf0 = 0, bvar = 0, brate = 0, bloud = 0;
    prosodyGetBaseline(bf0, bvar, brate, bloud);
    snprintf(line, sizeof(line), "已校 %dHz", (int)(bf0 + 0.5f));
    rText(line, PANEL_TEXT_X, (int16_t)(PANEL_SY + 48), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("按A重校两句", PANEL_TEXT_X, (int16_t)(PANEL_SY + 68), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  } else {
    rText("第1句 平淡读:", PANEL_TEXT_X, (int16_t)(PANEL_SY + 48), 1, PAL_TEXT, PANEL_MIX_DY);
    rText("「你好呀」", PANEL_TEXT_X, (int16_t)(PANEL_SY + 68), 1, PAL_METER_YELLOW, PANEL_MIX_DY);
  }
  int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "录音");
  rKeyHint((int16_t)(nx + 6), PANEL_HINT_Y, 'B', "重置");
}

// ---- ⑥ 跨代传承：家谱面板 + 归档 ----
// 画一个 16×16 剪影（1-bit，行优先，每行 2 字节，高位在左）：按行找连续段，一段一个矩形
static void drawSilhouette(const Ancestor &a, int16_t x, int16_t y) {
  for (uint8_t row = 0; row < 16; row++) {
    uint16_t bits = (uint16_t)(((uint16_t)a.sil[row * 2] << 8) | a.sil[row * 2 + 1]);
    if (!bits) continue;
    int16_t run = -1;
    for (uint8_t col = 0; col <= 16; col++) {
      bool on = (col < 16) && ((bits & (uint16_t)(0x8000 >> col)) != 0);
      if (on && run < 0) run = (int16_t)col;
      else if (!on && run >= 0) {
        rRectL((int16_t)(x + run), (int16_t)(y + row), (int16_t)(col - run), 1, PAL_TEXT);
        run = -1;
      }
    }
  }
}

// 归档当前这株：剪影 + 名字 + 最常听到的词 → 写进 NVM，然后开始下一代
static void archiveCurrentPlant(bool dryRun, uint32_t now) {
  const PetStats &s = petGetStats();
  Ancestor a;
  memset(&a, 0, sizeof(a));
  a.generation = lineageGeneration();
  a.stage = s.stage;
  a.growth = s.growth;
  a.mood = s.mood;
  a.positives = s.positives;
  a.talks = (uint16_t)(s.positives + s.negatives);
  uint8_t cnt = 0;
  a.favWord = wordCountFav(&cnt);                 // 这株最常听到的词
  a.favCount = cnt;
  static const char *const NAMES[6] = {"小芽", "豆豆", "团团", "苗苗", "花花", "阿绿"};
  copyUtf8(a.name, sizeof(a.name), NAMES[(a.generation - 1) % 6]);
  rSpriteSilhouette16(s.stage, 0, a.sil);         // 中心姿态的 16×16 剪影

  if (debugOn()) {
    Serial.print(F("[LINEAGE] archive gen=")); Serial.print(a.generation);
    Serial.print(F(" stage=")); Serial.print(a.stage);
    Serial.print(F(" name=")); Serial.print(a.name);
    Serial.print(F(" fav=")); Serial.print(a.favWord == 0xFF ? "-" : kwsWordText(a.favWord));
    Serial.print(F(" x")); Serial.print(a.favCount);
    Serial.print(F(" talks=")); Serial.print(a.talks);
    if (dryRun) Serial.print(F(" (dry run)"));
    Serial.println();
  }
  if (dryRun) return;                             // 演练：不落盘、不重置，宠物原样保留

  lineageArchive(a);                              // 追加一代并落盘
  wordCountReset();                               // 词频清零：新一代从头听
  petResetAll(now);                               // 当前这株归档，新的一株从种子开始
  gPrevDroop = 0;
  fxClear();
  gMode = APP_IDLE;
  gModeStartMs = now;
  char line[96];
  snprintf(line, sizeof(line), "第%u代 开始了…", (unsigned)lineageGeneration());
  bubbleSet(line, now, BUBBLE_CHAR_MS);
  gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS;
  saveNow("LINEAGE");
  soundPlay(SND_TEACH);
  rendererMarkAllDirty();
  if (debugOn()) logStatus("LINEAGE");
}

static void panelLineage(uint32_t now) {
  char right[24];
  snprintf(right, sizeof(right), "第%u代", (unsigned)lineageGeneration());
  panelTitle("家谱", right);
  uint8_t n = lineageCount();
  if (n == 0) {
    rText("还没有祖先", PANEL_TEXT_X, (int16_t)(PANEL_SY + 34), 1, PAL_TEXT_DIM);
    rText("长按B移栽 留下记忆", PANEL_TEXT_X, PANEL_HINT_Y, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
    return;
  }
  if (gLineageCursor >= n) gLineageCursor = (uint8_t)(n - 1);
  // 剪影行：最多显示最近 4 代（左旧右新），光标所在的高亮
  uint8_t show = (n < 4) ? n : 4;
  for (uint8_t k = 0; k < show; k++) {
    uint8_t idx = (uint8_t)(n - 1 - k);           // k=0 → 最近一代
    int16_t x = (int16_t)(PANEL_X + 6 + (show - 1 - k) * 17);
    int16_t y = (int16_t)(PANEL_Y + 15);
    if (idx == gLineageCursor) rRectL((int16_t)(x - 1), (int16_t)(y - 1), 18, 18, PAL_HUD_BG_HI);
    drawSilhouette(lineageGet(idx), x, y);
  }
  const Ancestor &a = lineageGet(gLineageCursor);
  char line[64];
  snprintf(line, sizeof(line), "第%u代 %s", (unsigned)a.generation, a.name);
  rText(line, PANEL_TEXT_X, (int16_t)(PANEL_SY + 64), 1, PAL_TEXT, PANEL_MIX_DY);
  if (a.favWord != 0xFF) snprintf(line, sizeof(line), "爱听「%s」", kwsWordText(a.favWord));
  else snprintf(line, sizeof(line), "没听过话");
  rText(line, PANEL_TEXT_X, (int16_t)(PANEL_SY + 80), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  if (gLineageHoldMs != 0) {                      // 长按 B 的进度条：满了就移栽
    uint32_t el = now - gLineageHoldMs;
    int16_t full = (int16_t)(PANEL_W - 12);
    int16_t w = (el >= LINEAGE_HOLD_MS) ? full : (int16_t)((int32_t)full * (int32_t)el / (int32_t)LINEAGE_HOLD_MS);
    rRectL((int16_t)(PANEL_X + 6), (int16_t)(PANEL_Y + PANEL_H - 10), full, 3, PAL_GAUGE_SLOT);
    rRectL((int16_t)(PANEL_X + 6), (int16_t)(PANEL_Y + PANEL_H - 10), w, 3, PAL_METER_YELLOW);
  } else {
    rText("长按B移栽 C返回", PANEL_TEXT_X, PANEL_HINT_Y, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  }
}

// ---- 手绘像素小番茄图元（7×7 逻辑像素 = 14×14 屏幕像素，昼夜双模式自动适配）----
// state: 0=未完成暗槽  1=当前进行中（金黄脉冲）  2=已完成（红熟带高光）
static void drawTomato(int16_t lx, int16_t ly, uint8_t state) {
  if (state == 0) {
    // 暗槽轮廓小番茄
    rRectL((int16_t)(lx + 2), ly, 3, 1, PAL_STEM_DARK);
    rRectL((int16_t)(lx + 1), (int16_t)(ly + 1), 5, 5, PAL_GAUGE_SLOT);
    rRectL(lx, (int16_t)(ly + 2), 7, 3, PAL_GAUGE_SLOT);
    return;
  }
  uint8_t body = (state == 2) ? PAL_HEART : PAL_STAR;
  uint8_t shade = (state == 2) ? PAL_METER_RED : PAL_SUN_EDGE;
  // 绿叶蒂（顶部居中 + 两侧小叶）
  rRectL((int16_t)(lx + 3), ly, 1, 2, PAL_LEAF_HI);
  rRectL((int16_t)(lx + 2), (int16_t)(ly + 1), 3, 1, PAL_LEAF);
  // 圆润果身（圆角 7×5）
  rRectL((int16_t)(lx + 1), (int16_t)(ly + 2), 5, 5, body);
  rRectL(lx, (int16_t)(ly + 3), 7, 3, body);
  // 底部微暗立体感 + 左上 1×1 亮高光
  rRectL((int16_t)(lx + 2), (int16_t)(ly + 6), 3, 1, shade);
  rRectL((int16_t)(lx + 1), (int16_t)(ly + 3), 1, 1, PAL_TEXT);
}

// ---- 番茄钟（精雕像素复古表盘 + 12 段高光能量条 + 4 颗番茄周期槽 + 伴读联动）----
static void panelPomo(uint32_t now) {
  const PomoState &p = pomoGet();
  bool blinkHalf = ((now / 500) & 1) != 0;
  bool distract = (p.distractMs > 0);
  bool resetConfirm = (gPomoResetConfirmUntilMs != 0 && (int32_t)(gPomoResetConfirmUntilMs - now) > 0);

  // 1) 标题行：左画 7×7 像素小番茄 + 标题；右画彩色阶段胶囊标签
  drawTomato((int16_t)(PANEL_X + 3), (int16_t)(PANEL_Y + 2),
             (p.phase == POMO_FOCUS) ? (blinkHalf ? 1 : 2) : 2);
  rText("番茄钟", (int16_t)(PANEL_TEXT_X + 16), PANEL_TITLE_Y, 1, PAL_TEXT);

  const char *badgeTxt = "准备";
  uint8_t badgeBg = PAL_GAUGE_SLOT;
  uint8_t badgeFg = PAL_TEXT;
  if (distract) {
    badgeTxt = "分心";
    badgeBg = blinkHalf ? PAL_METER_RED : PAL_HEART;
    badgeFg = PAL_OUTLINE;
  } else if (p.phase == POMO_FOCUS) {
    badgeTxt = "专注";
    badgeBg = PAL_GAUGE_WATER;
    badgeFg = PAL_OUTLINE;
  } else if (p.phase == POMO_BREAK) {
    badgeTxt = p.longBreak ? "长休" : "休息";
    badgeBg = p.longBreak ? PAL_STAR : PAL_METER_GREEN;
    badgeFg = PAL_OUTLINE;
  } else if (p.phase == POMO_PAUSED) {
    badgeTxt = "暂停";
    badgeBg = PAL_STAR;
    badgeFg = PAL_OUTLINE;
  }
  int16_t bx = (int16_t)(PANEL_X + PANEL_W - 22);
  rPillL(bx, (int16_t)(PANEL_Y + 1), 19, 9, badgeBg, PAL_HUD_BORDER, -1);
  rText(badgeTxt, (int16_t)(bx * 2 + 3), (int16_t)(PANEL_Y * 2 + 2), 1, badgeFg);
  rRectL((int16_t)(PANEL_X + 3), (int16_t)(PANEL_Y + 11), (int16_t)(PANEL_W - 6), 1, PAL_HUD_BORDER);

  // 2) 复古内凹数字表盘框（框线与数字颜色随阶段呼应，运行时冒号 0.5s 轻柔眨动）
  uint8_t boxBorder = distract ? PAL_METER_RED
                    : (p.phase == POMO_FOCUS) ? PAL_GAUGE_WATER
                    : (p.phase == POMO_BREAK) ? (p.longBreak ? PAL_STAR : PAL_METER_GREEN)
                    : (p.phase == POMO_PAUSED) ? PAL_STAR : PAL_HUD_BORDER;
  uint8_t timeCol = distract ? PAL_METER_RED
                  : (p.phase == POMO_BREAK) ? (p.longBreak ? PAL_STAR_HI : PAL_LEAF_HI)
                  : (p.phase == POMO_PAUSED) ? PAL_STAR : PAL_TEXT;
  rPillL((int16_t)(PANEL_X + 4), (int16_t)(PANEL_Y + 13), (int16_t)(PANEL_W - 8), 16, PAL_OUTLINE, boxBorder, -1);

  char buf[16];
  bool running = (p.phase == POMO_FOCUS || p.phase == POMO_BREAK) && !distract;
  if (p.phase == POMO_IDLE) snprintf(buf, sizeof(buf), "%02u:00", (unsigned)p.focusMin);
  else pomoFormat(buf, sizeof(buf), running && blinkHalf);
  int16_t w = rTextWidth(buf, 3);
  rText(buf, (int16_t)(PANEL_SX + (PANEL_SW - w) / 2), (int16_t)(PANEL_SY + 32), 3, timeCol);

  // 3) 12 段高光胶囊能量进度条（与主界面顶栏血条统一视觉语言）
  int16_t barX0 = (int16_t)(PANEL_X + 8);
  int16_t barY = (int16_t)(PANEL_Y + 31);
  uint8_t filledSeg = 0;
  if (p.phase != POMO_IDLE && p.totalMs > 0) {
    uint32_t done = p.totalMs - p.remainMs;
    filledSeg = (uint8_t)((done * 12UL + p.totalMs / 24UL) / p.totalMs);
    if (filledSeg > 12) filledSeg = 12;
  }
  uint8_t barCol = distract ? PAL_METER_RED
                 : (p.phase == POMO_BREAK) ? (p.longBreak ? PAL_STAR : PAL_METER_GREEN)
                 : PAL_GAUGE_WATER;
  uint8_t hiCol = distract ? PAL_HEART_HI
                : (p.phase == POMO_BREAK) ? (p.longBreak ? PAL_STAR_HI : PAL_LEAF_HI)
                : PAL_GAUGE_WATER_HI;
  for (uint8_t i = 0; i < 12; i++) {
    int16_t sx = (int16_t)(barX0 + i * 5);
    bool isHead = running && (i == filledSeg) && (filledSeg < 12) && blinkHalf;
    if (i < filledSeg) {
      rRectL(sx, barY, 4, 4, barCol);
      rRectL(sx, barY, 4, 1, hiCol);
    } else if (isHead) {
      // 前沿格微亮提示正在蓄能推进
      rRectL(sx, barY, 4, 4, PAL_GAUGE_SLOT);
      rRectL(sx, barY, 4, 1, barCol);
    } else {
      rRectL(sx, barY, 4, 4, PAL_GAUGE_SLOT);
    }
  }

  // 4) 4 颗像素番茄周期徽章 + 右侧档位/分心/累计统计
  for (uint8_t i = 0; i < POMO_CYCLE_TARGET; i++) {
    uint8_t st = 0;
    if (i < p.cyclePos) st = 2;
    else if (i == p.cyclePos && p.phase == POMO_FOCUS) st = blinkHalf ? 1 : 0;
    drawTomato((int16_t)(PANEL_X + 5 + i * 9), (int16_t)(PANEL_Y + 39), st);
  }
  char stat[20];
  int16_t statX = (int16_t)(PANEL_SX + 84);
  int16_t statY = (int16_t)(PANEL_SY + 78);
  if (distract) {
    uint32_t ds = (p.distractMs + 999UL) / 1000UL;
    snprintf(stat, sizeof(stat), "暂停%lus", (unsigned long)ds);
    rText(stat, statX, statY, 1, PAL_METER_RED, PANEL_MIX_DY);
  } else if (p.phase == POMO_IDLE) {
    snprintf(stat, sizeof(stat), "%u/%u分", (unsigned)p.focusMin, (unsigned)p.breakMin);
    rText(stat, statX, statY, 1, PAL_TEXT, PANEL_MIX_DY);
  } else {
    snprintf(stat, sizeof(stat), "累计%u", (unsigned)p.doneTotal);
    rText(stat, statX, statY, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  }

  // 5) 底部动态按键提示（复古像素键帽，随状态精确变化）
  if (resetConfirm) {
    rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'B', "再按确认重置");
  } else if (p.phase == POMO_IDLE) {
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "开始");
    rText(" 上下选", nx, PANEL_HINT_Y, 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  } else if (p.phase == POMO_FOCUS) {
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "暂停");
    rKeyHint((int16_t)(nx + 6), PANEL_HINT_Y, 'B', "重置");
  } else if (p.phase == POMO_PAUSED) {
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "继续");
    rKeyHint((int16_t)(nx + 6), PANEL_HINT_Y, 'B', "重置");
  } else {
    int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "暂停");
    rKeyHint((int16_t)(nx + 6), PANEL_HINT_Y, 'B', "跳过");
  }
}

// ---- 教它认词（C 端重构版：明示当前选词 + 已教状态 + 实时音量条 + 试说/录词）----
static void panelSampler(uint32_t now) {
  (void)now;
  char right[12];
  snprintf(right, sizeof(right), "%u/%u", (unsigned)kwsUserTemplateCount(), (unsigned)kwsWordCount());
  panelTitle("教它认词", right);

  // 1) 实时音量条（12 段）
  uint8_t lit = (uint8_t)((gSampleLevel + 1) / 2);
  for (uint8_t i = 0; i < 12; i++) {
    uint8_t col = (i < 8) ? PAL_METER_GREEN : ((i < 11) ? PAL_METER_YELLOW : PAL_METER_RED);
    rRectL((int16_t)(PANEL_X + 6 + i * 5), (int16_t)(PANEL_Y + 14), 4, 4, (i < lit) ? col : PAL_GAUGE_SLOT);
  }

  // 2) 选词内凹胶囊框：清晰展示「< 真棒 >」+ 已教/未教 状态标（彻底告别盲教词）
  bool trained = kwsHasUserTemplate((uint8_t)gSampleWord);
  rPillL((int16_t)(PANEL_X + 4), (int16_t)(PANEL_Y + 21), (int16_t)(PANEL_W - 8), 13,
         PAL_OUTLINE, trained ? PAL_METER_GREEN : PAL_HUD_BORDER, -1);
  rText("<", (int16_t)(PANEL_TEXT_X + 2), (int16_t)(PANEL_SY + 52), 1, PAL_TEXT_DIM);
  rText(kwsWordText((uint8_t)gSampleWord), (int16_t)(PANEL_TEXT_X + 12), (int16_t)(PANEL_SY + 46), 1, PAL_METER_YELLOW);
  rText(">", (int16_t)(PANEL_TEXT_X + 66), (int16_t)(PANEL_SY + 52), 1, PAL_TEXT_DIM);
  // 右侧「已教 / 未教」小状态标签
  int16_t sbx = (int16_t)(PANEL_X + PANEL_W - 24);
  rPillL(sbx, (int16_t)(PANEL_Y + 23), 18, 9, trained ? PAL_METER_GREEN : PAL_GAUGE_SLOT, PAL_HUD_BORDER, -1);
  rText(trained ? "已教" : "未教", (int16_t)(sbx * 2 + 2), (int16_t)(PANEL_SY + 46), 1,
        trained ? PAL_OUTLINE : PAL_TEXT_DIM);

  // 3) 试说反馈行（替代原先极客参数堆叠）
  char line[32];
  if (gSampleHas) {
    if (gSampleKws.status == KWS_OK) {
      snprintf(line, sizeof(line), "听到「%s」", gSampleKws.text);
      rText(line, PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_METER_GREEN, PANEL_MIX_DY);
    } else if (gSamplePf.valid) {
      snprintf(line, sizeof(line), "语气%+.2f 未认词", (double)gSampleTone);
      rText(line, PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT, PANEL_MIX_DY);
    } else {
      rText("没听清 再试一次", PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
    }
  } else {
    rText("上下选词 按B录词", PANEL_TEXT_X, (int16_t)(PANEL_SY + 74), 1, PAL_TEXT_DIM, PANEL_MIX_DY);
  }

  // 4) 底部复古像素键帽提示
  int16_t nx = rKeyHint(PANEL_TEXT_X, PANEL_HINT_Y, 'A', "试说");
  rKeyHint((int16_t)(nx + 6), PANEL_HINT_Y, 'B', "录词");
}

// 面板总绘制（由场景回调调用；喂养主界面不画）
static void panelDraw(uint32_t now) {
  if (gApp == APPID_FEED) return;
  rPillL(PANEL_X, PANEL_Y, PANEL_W, PANEL_H, PAL_HUD_BG, PAL_HUD_BORDER, PAL_HUD_BG_HI);
  switch (gApp) {
    case APPID_MENU:    panelMenu(); break;
    case APPID_CALIB:   panelCalib(now); break;
    case APPID_GUIDE:   panelGuide(now); break;
    case APPID_POMO:    panelPomo(now); break;
    case APPID_SAMPLER: panelSampler(now); break;
    case APPID_LINEAGE: panelLineage(now); break;
    default: break;
  }
}

// 面板内容签名：任何会改变面板像素的量都揉进去，签名变了才登记脏区
static uint32_t panelSignature(uint32_t now) {
  uint32_t h = 2166136261UL;
  h = sigMix(h, (uint32_t)gApp);
  h = sigMix(h, (uint32_t)gMenuCursor);
  h = sigMix(h, (uint32_t)gMenuScroll);
  h = sigMix(h, (uint32_t)gGuidePage);
  h = sigMix(h, (gApp == APPID_GUIDE) ? (now / 450UL) : 0UL);   // 引导页小动画节拍
  h = sigMix(h, (uint32_t)gCalibStep);
  h = sigMix(h, (uint32_t)gCalibLevel);
  h = sigMix(h, prosodyBaselineReady() ? 1UL : 0UL);
  h = sigMix(h, (uint32_t)gMode);
  const PomoState &p = pomoGet();
  h = sigMix(h, (uint32_t)p.phase);
  h = sigMix(h, p.remainMs / 1000UL);
  h = sigMix(h, (uint32_t)p.focusMin);
  h = sigMix(h, (uint32_t)p.breakMin);
  h = sigMix(h, (uint32_t)p.cyclePos);
  h = sigMix(h, (uint32_t)p.doneTotal);
  h = sigMix(h, p.longBreak ? 1UL : 0UL);
  h = sigMix(h, p.distractMs / 1000UL);
  if (gApp == APPID_POMO && (p.phase == POMO_FOCUS || p.phase == POMO_BREAK || p.distractMs > 0)) {
    h = sigMix(h, now / 500UL);   // 冒号与前沿格 0.5s 脉冲节拍
  }
  bool rc = (gPomoResetConfirmUntilMs != 0 && (int32_t)(gPomoResetConfirmUntilMs - now) > 0);
  h = sigMix(h, rc ? 1UL : 0UL);
  h = sigMix(h, (uint32_t)gSampleWord);
  h = sigMix(h, (uint32_t)kwsUserTemplateCount());
  h = sigMix(h, soundIsMuted() ? 1UL : 0UL);
  h = sigMix(h, gEchoAlways ? 1UL : 0UL);
  h = sigMix(h, gSampleHas ? 1UL : 0UL);
  h = sigMix(h, (uint32_t)(gSamplePf.f0Mean * 10.0f));
  h = sigMix(h, (uint32_t)(gSamplePf.f0Range * 10.0f));
  h = sigMix(h, (uint32_t)(gSamplePf.rate * 10.0f));
  h = sigMix(h, (uint32_t)gSampleKws.wordId);
  h = sigMix(h, (uint32_t)gSampleLevel);
  h = sigMix(h, (uint32_t)lineageCount());
  h = sigMix(h, (uint32_t)lineageGeneration());
  h = sigMix(h, (uint32_t)gLineageCursor);
  h = sigMix(h, gLineageHoldMs ? (now / 100UL) : 0UL);   // 长按进度条
  return h;
}

// ---- 子功能按键分发 ----
static void appHandleKeys(bool confirm, bool keyB, bool keyC,
                          bool up, bool down, bool left, bool right, uint32_t now) {
  switch (gApp) {
    case APPID_MENU:
      if (up)   { gMenuCursor = (uint8_t)((gMenuCursor + MENU_ITEM_COUNT - 1) % MENU_ITEM_COUNT); soundPlay(SND_TAP); }
      if (down) { gMenuCursor = (uint8_t)((gMenuCursor + 1) % MENU_ITEM_COUNT); soundPlay(SND_TAP); }
      if (confirm) {
        if (gMenuCursor == 2) {
          // 摆件模式：一键直达纯净生态缸（隐藏 HUD + 蜗牛爬过），任意按键或摇动退出
          appSetApp(APPID_FEED, now);
          gEcoMode = true;
          gEcoEnterMs = now;
          gSnailStartMs = now + 2000UL;
          gSnailX = -99;
          rendererMarkAllDirty();
          if (debugOn()) Serial.println(F("[ECO] enter by menu"));
        } else if (gMenuCursor == 5) {
          // 学舌回话开关：菜单内原地切换并持久化
          bool nextMimic = !gEchoAlways;
          gEchoAlways = nextMimic;
          prefsSetMimicEnabled(nextMimic);
          gPanelSigValid = false;
          soundPlay(SND_CLICK);
          bubbleSet(nextMimic ? "学舌已开启! 对我说说话" : "学舌已关闭", now, 0);
          if (debugOn()) { Serial.print(F("[MIMIC] enabled=")); Serial.println(nextMimic ? 1 : 0); }
        } else if (gMenuCursor == 6) {
          // 声音开关：菜单内原地切换静音并持久化，操作零跳转
          bool nextMute = !soundIsMuted();
          soundSetMuted(nextMute);
          prefsSetSoundMuted(nextMute);
          gPanelSigValid = false;
          gTagSigValid = false;
          if (!nextMute) soundPlay(SND_CLICK);
          bubbleSet(nextMute ? "已静音" : "声音已开启", now, 0);
          if (debugOn()) { Serial.print(F("[SOUND] muted=")); Serial.println(nextMute ? 1 : 0); }
        } else {
          static const AppId MAP[MENU_ITEM_COUNT] = {
            APPID_FEED, APPID_POMO, APPID_FEED, APPID_CALIB, APPID_SAMPLER, APPID_MENU, APPID_MENU, APPID_GUIDE, APPID_LINEAGE
          };
          AppId target = MAP[gMenuCursor];
          if (target == APPID_CALIB) { gCalibStep = 0; gCalibFromGuide = false; }
          if (target == APPID_GUIDE) { gGuidePage = 0; gGuideFromBoot = false; }
          appSetApp(target, now);
        }
      }
      if (keyC) appSetApp(APPID_FEED, now);
      break;

    case APPID_GUIDE:
      if (left && gGuidePage > 0) {
        gGuidePage--;
        guideUpdateBubble(gGuidePage, now);
        soundPlay(SND_TAP);
      }
      if (right && gGuidePage + 1 < GUIDE_PAGE_COUNT) {
        gGuidePage++;
        guideUpdateBubble(gGuidePage, now);
        soundPlay(SND_TAP);
      }
      if (confirm) {
        if (gGuidePage + 1 < GUIDE_PAGE_COUNT) {
          gGuidePage++;
          guideUpdateBubble(gGuidePage, now);
          soundPlay(SND_TAP);
        } else {
          // 第 4 页按 A：标记完成引导并直接跳到声音校准页开始第 1 句
          if (!prefsOnboardDone()) prefsSetOnboardDone(true);
          gCalibStep = 0;
          gCalibFromGuide = true;
          appSetApp(APPID_CALIB, now);
        }
      }
      if (keyC) {
        // 随时可跳过新手引导：不强迫用户，记为已完成并回到对应界面
        if (!prefsOnboardDone()) prefsSetOnboardDone(true);
        if (gGuideFromBoot) {
          gGuideFromBoot = false;
          appSetApp(APPID_FEED, now);
          bubbleSet("按A说说话 C开菜单", now, BUBBLE_CHAR_MS);
        } else {
          appSetApp(APPID_MENU, now);
        }
      }
      break;

    case APPID_CALIB:
      if (confirm && (gMode == APP_IDLE || gMode == APP_SLEEP)) {
        if (gMode == APP_SLEEP) wakeUp(now, false);
        if (gCalibStep >= CALIB_SENTENCES) gCalibStep = 0;   // 刚完成再按 A = 重新校准
        startListening(LISTEN_CALIB, now);
      }
      if (keyB && gMode == APP_IDLE) {
        prosodyResetBaseline();
        prefsClearVoiceBase();
        gCalibStep = 0;
        gPanelSigValid = false;
        soundPlay(SND_TAP);
        bubbleSet("已重置 请按A重新校准", now, 0);
      }
      if (keyC) {
        gCalibFromGuide = false;
        appSetApp(gGuideFromBoot ? APPID_FEED : APPID_MENU, now);
        gGuideFromBoot = false;
      }
      break;

    case APPID_POMO: {
      const PomoState &p = pomoGet();
      if (confirm) {
        gPomoResetConfirmUntilMs = 0;
        PomoPhase before = p.phase;
        pomoToggle(now);
        soundPlay(SND_CLICK);
        if (before == POMO_IDLE) {
          bubbleSet("专注中…一起加油", now, BUBBLE_CHAR_MS);
          fxSpawn(FX_SPARK, 3, 210, 110, 26, 18);
        } else if (pomoGet().phase == POMO_PAUSED) {
          bubbleSet("先暂停一下", now, 0);
        } else if (pomoGet().phase == POMO_FOCUS) {
          bubbleSet("继续保持节奏!", now, 0);
        }
      }
      if (keyB) {
        if (p.phase == POMO_BREAK || (p.phase == POMO_PAUSED && p.resumePhase == POMO_BREAK)) {
          // 休息中按 B：一键跳过休息回到待机就绪
          gPomoResetConfirmUntilMs = 0;
          pomoSkipBreak();
          soundPlay(SND_TAP);
          bubbleSet("跳过休息 按A开始", now, 0);
        } else if (p.phase == POMO_FOCUS && p.totalMs > p.remainMs && (p.totalMs - p.remainMs) >= 60000UL) {
          // 专注已超 1 分钟：按 B 需 2.2s 内二次确认，防止辛辛苦苦专注半天手滑清空
          if (gPomoResetConfirmUntilMs != 0 && (int32_t)(gPomoResetConfirmUntilMs - now) > 0) {
            gPomoResetConfirmUntilMs = 0;
            pomoReset();
            soundPlay(SND_TAP);
            bubbleSet("已重置 准备就绪", now, 0);
          } else {
            gPomoResetConfirmUntilMs = now + POMO_RESET_CONFIRM_MS;
            soundPlay(SND_TAP);
            bubbleSet("再按B确认重置", now, 0);
          }
        } else {
          gPomoResetConfirmUntilMs = 0;
          pomoReset();
          soundPlay(SND_TAP);
        }
      }
      // 待机时上下键切换 4 套专注/休息档位（15/3、25/5、45/10、50/10）
      if (p.phase == POMO_IDLE) {
        if (up)   { pomoCycleFocus(-1); soundPlay(SND_TAP); }
        if (down) { pomoCycleFocus(1);  soundPlay(SND_TAP); }
      }
      if (keyC) {
        gPomoResetConfirmUntilMs = 0;
        // 番茄钟运行中按 C 直接回主界面（继续后台倒计时并在顶栏显示）；未开始则回菜单
        appSetApp(pomoIsActive() ? APPID_FEED : APPID_MENU, now);
      }
      break;
    }

    case APPID_SAMPLER:
      if (up || left)    { gSampleWord = (int8_t)((gSampleWord + 15) % 16); soundPlay(SND_TAP); }
      if (down || right) { gSampleWord = (int8_t)((gSampleWord + 1) % 16);  soundPlay(SND_TAP); }
      if (confirm && (gMode == APP_IDLE || gMode == APP_SLEEP)) {
        if (gMode == APP_SLEEP) wakeUp(now, false);
        startListening(LISTEN_SAMPLE, now);
      }
      if (keyB && (gMode == APP_IDLE || gMode == APP_SLEEP)) {
        if (gMode == APP_SLEEP) wakeUp(now, false);
        gTeachWord = gSampleWord;
        startListening(LISTEN_TEACH, now);
      }
      if (keyC) appSetApp(APPID_MENU, now);
      break;

    case APPID_LINEAGE:                          // B 键在这里是「长按移栽」，由主循环单独处理
      if (up && gLineageCursor + 1 < lineageCount())   { gLineageCursor++; soundPlay(SND_TAP); }
      if (down && gLineageCursor > 0)                  { gLineageCursor--; soundPlay(SND_TAP); }
      if (keyC) appSetApp(APPID_MENU, now);
      break;

    default: break;
  }
}

// ---- 番茄钟事件 → 翻译成伴读植物行为（里程碑 / 专注完成 / 大休息 / 休息结束）----
static void appHandleApps(uint32_t now) {
  // 1) 专注里程碑（25% / 50% / 75%）：伴读植物眨眼冒星，静默正向鼓励
  uint8_t ms = pomoMilestone();
  if (ms > 0) {
    int16_t cx = (int16_t)((gPlantBaseX + 24) * 2);
    fxSpawn(FX_SPARK, 3, cx, 108, 30, 18);
    if (ms == 50) bubbleSet("过半啦 保持节奏!", now, BUBBLE_CHAR_MS);
    else if (ms == 75) bubbleSet("马上就完成了!", now, BUBBLE_CHAR_MS);
    if (debugOn()) { Serial.print(F("[POMO] milestone=")); Serial.print(ms); Serial.println('%'); }
  }

  // 2) 专注完成：奖励成长 + 后景专注花园种一朵花 + 播放专属钟声（满 4 颗进大休息额外加心情）
  if (pomoFocusFinished()) {
    const PomoState &p = pomoGet();
    applyEmotion("专注完成", POMO_REWARD_SCORE, SRC_TEXT, TONE_FLAT, now);
    if (p.longBreak) {
      petAddMood(5, now);                           // 满 4 颗番茄大周期额外奖励心情
      saveNow("POMO_CYCLE");
    }
    soundPlay(SND_POMO_DONE);                       // 专属温暖四音钟声（覆盖普通开心音效）
    int16_t cx = (int16_t)((gPlantBaseX + 24) * 2);
    fxSpawn(FX_PETAL, p.longBreak ? 8 : 4, cx, 105, 42, 24);
    fxSpawn(FX_STAR,  p.longBreak ? 6 : 3, cx, 102, 38, 22);
    if (p.longBreak) bubbleSet("大休息! 辛苦啦", now, BUBBLE_CHAR_MS);
    else bubbleSet("休息一下 喝口水吧", now, BUBBLE_CHAR_MS);
    // 专注花园：每完成一次专注，后景草地多一朵花，花色取上一句话的语气
    uint8_t before = gardenCount();
    gardenAdd(flowerColorFor(gLastToneKind));
    rendererMarkAllDirty();
    if (debugOn()) {
      Serial.print(F("[GARDEN] +1 flower (tone=")); Serial.print((int)gLastToneKind);
      Serial.print(F(") count=")); Serial.print(gardenCount());
      Serial.print(F(" was=")); Serial.println(before);
      Serial.print(F("[POMO] focus done total=")); Serial.print(p.doneTotal);
      Serial.print(F(" min=")); Serial.print(p.totalFocusMin);
      Serial.print(F(" cycle=")); Serial.print(p.cyclePos);
      Serial.print(F(" longBreak=")); Serial.println(p.longBreak ? 1 : 0);
    }
  }

  // 3) 休息结束：轻柔提醒铃，回到待机就绪等用户按 A 开启下一轮
  if (pomoBreakFinished()) {
    soundPlay(SND_POMO_BREAK);
    bubbleSet("休息结束 按A继续", now, BUBBLE_CHAR_MS);
    if (debugOn()) Serial.println(F("[POMO] break finished -> ready"));
  }

  // 4) 休息期间伴读氛围：每 9 秒轻柔飘 1 颗音符粒子
  if (pomoGet().phase == POMO_BREAK && gMode == APP_IDLE &&
      (uint32_t)(now - gPomoLastBreakFxMs) >= 9000UL) {
    gPomoLastBreakFxMs = now;
    int16_t cx = (int16_t)((gPlantBaseX + 24) * 2);
    fxSpawn(FX_NOTE, 1, cx, 108, 20, 12);
  }
}

// =====================================================================
// 六个「奇思妙想」的实现
// =====================================================================
// ---- ① 心情调色板：按心情给整个白天世界换一套「颜色气质」（夜晚 1-bit 不受影响）----
static void applyMoodLook(uint32_t now) {
  (void)now;
  float sat = 1.0f, warm = 0.0f, dim = 0.0f;
  if (gLookOverride) {                               // 串口 look 覆盖（验收用）
    sat = gLookOvSat; warm = gLookOvWarm; dim = gLookOvDim;
  } else if (gEcoMode) {                             // 生态缸：收一点，像个安静的摆件
    sat = LOOK_ECO_SAT; dim = LOOK_ECO_DIM;
  } else if (pomoGet().phase == POMO_FOCUS) {         // 专注中：安静偏冷
    sat = LOOK_FOCUS_SAT; warm = LOOK_FOCUS_WARM; dim = LOOK_FOCUS_DIM;
  } else {
    switch (gMoodState) {
      case MOOD_HAPPY:    sat = LOOK_HAPPY_SAT;   warm = LOOK_HAPPY_WARM;   break;   // 开心：更艳更暖
      case MOOD_SAD:      sat = LOOK_SAD_SAT;     warm = LOOK_SAD_WARM;     dim = LOOK_SAD_DIM;     break;   // 难过：褪色偏冷
      case MOOD_THIRSTY:  sat = LOOK_THIRSTY_SAT; warm = LOOK_THIRSTY_WARM; dim = LOOK_THIRSTY_DIM; break;   // 口渴：干燥发黄
      case MOOD_SLEEPING: sat = LOOK_SLEEP_SAT;   warm = LOOK_SLEEP_WARM;   dim = LOOK_SLEEP_DIM;   break;   // 睡觉：压暗偏冷
      default: break;
    }
  }
  rendererSetMoodLook(sat, warm, dim);               // 参数没变时内部直接返回，不会整屏重画
}

// ---- ② 语气回声：它听不懂字，但会学你说话的样子 ----
// 五声音阶吸附：把任意半音偏移吸到最近的五声音阶音上，哼出来才像音乐而不是警报器
static const int8_t PENTA[11] = {0, 2, 4, 7, 9, 12, 14, 16, 19, 21, 24};
static int8_t snapPenta(int8_t s) {
  int16_t v = (int16_t)s + 12;                       // 平移到 0..24
  if (v < 0) v = 0;
  if (v > 24) v = 24;
  int8_t best = PENTA[0];
  int16_t bestD = 99;
  for (uint8_t i = 0; i < 11; i++) {
    int16_t d = (int16_t)abs((int)v - (int)PENTA[i]);
    if (d < bestD) { bestD = d; best = PENTA[i]; }
  }
  return (int8_t)(best - 12);                        // 还原成相对半音
}

// ---- ② 植物语学舌回话：模仿你的语调起伏 + 语速节奏 + 句长 + 疑问尾音，并同步张嘴演出 ----
static bool playMimicReply(const ProsodyFeat &pf, ToneKind kind) {
  float semi[ECHO_SEGS];
  float tailRise = 0.0f;
  uint8_t n = prosodyMimicContour(semi, ECHO_SEGS, tailRise);
  if (n < ECHO_MIN_SEGS) return false;               // 轮廓太短（没听清）就不回话

  // 1) 疑问调判定：句末相对句首上扬 ≥ MIMIC_QUESTION_SEMI 且尾音本身偏高
  gLastWasQuestion = (tailRise >= MIMIC_QUESTION_SEMI) && (semi[n - 1] > 1.2f);

  // 2) 情绪基准音色：开心偏亮、低落偏柔、吓一跳偏脆、平淡/疑问可爱中音
  float baseHz = (float)ECHO_BASE_HZ;
  gMimicStyle = 0;
  if (kind == TONE_UP) { baseHz = 988.0f; gMimicStyle = 0; }          // B5：欢快明亮
  else if (kind == TONE_SAD) { baseHz = 659.0f; gMimicStyle = 3; }    // E5：轻柔安慰
  else if (kind == TONE_SHOUT) { baseHz = 784.0f; gMimicStyle = 2; }  // G5：吓一跳
  if (gLastWasQuestion && kind != TONE_SHOUT) gMimicStyle = 1;        // 疑问歪头

  // 3) 语速映射音长：说得越快回得越蹦豆子，说得越慢回得越悠长
  uint16_t baseDur = ECHO_NOTE_MS;
  if (pf.rate >= 5.5f) baseDur = 52;
  else if (pf.rate >= 4.2f) baseDur = 64;
  else if (pf.rate > 0.1f && pf.rate < 3.0f) baseDur = 104;
  else if (pf.rate > 0.1f && pf.rate < 3.8f) baseDur = 84;

  uint16_t freqs[ECHO_SEGS], durs[ECHO_SEGS];
  for (uint8_t i = 0; i < n; i++) {
    float s = semi[i] * ECHO_SEMI_SCALE;
    if (s > (float)ECHO_MAX_SEMI) s = (float)ECHO_MAX_SEMI;
    if (s < (float)-ECHO_MAX_SEMI) s = (float)-ECHO_MAX_SEMI;
    int8_t st = snapPenta((int8_t)lroundf(s));
    freqs[i] = (uint16_t)(baseHz * powf(2.0f, (float)st / 12.0f));
    // 尾音轻轻拉长 1.45×，模拟中文句末语气词（呀~/呢~/吗?）的自然拖音
    durs[i] = (i == n - 1) ? (uint16_t)(baseDur * 145 / 100) : baseDur;
  }
  soundPlayEcho(freqs, durs, n);
  gEchoPending = true;
  gMimicTalking = !soundIsMuted();                   // 非静音时启动实时嘴型/点头同步
  fxSpawn(FX_NOTE, 2, (int16_t)((gPlantBaseX + 24) * 2), 108, 28, 16);
  if (debugOn()) {
    Serial.print(F("[MIMIC] notes=")); Serial.print(n);
    Serial.print(F(" rate=")); Serial.print(pf.rate, 1);
    Serial.print(F(" dur=")); Serial.print(baseDur);
    Serial.print(F(" tailRise=")); Serial.print(tailRise, 1);
    Serial.print(F(" q=")); Serial.print(gLastWasQuestion ? 1 : 0);
    Serial.print(F(" baseHz=")); Serial.print((int)baseHz);
    Serial.print(F(" | hz="));
    for (uint8_t i = 0; i < n; i++) { Serial.print(freqs[i]); Serial.print(' '); }
    Serial.println();
  }
  return true;
}

// 兼容旧调用（采样室试说回放用）
static bool playToneEcho() {
  ProsodyFeat dummy;
  memset(&dummy, 0, sizeof(dummy));
  dummy.rate = gSampleHas ? gSamplePf.rate : 4.5f;
  return playMimicReply(dummy, TONE_FLAT);
}

// ---- ④ 隐藏咒语：特定的词 × 特定的时间/状态 → 特殊反应 ----
// 返回 true = 这句话被咒语接管，不再走普通喂养
static bool castSpell(const char *text, uint32_t now) {
  if (!text || !text[0]) return false;
  if (!strstr(text, "喜欢你")) gLoveStreak = 0;      // 中间插了别的话 → 连击清零
  if (strstr(text, "晚安")) {
    if (!gWorldNight) return false;                  // 白天说晚安 → 当普通句子处理
    enterSleep(now);                                 // 夜里说晚安 → 真的去睡
    bubbleSet("晚安…我会梦见你", now, BUBBLE_REPLY_CHAR_MS);
    soundPlay(SND_PURR);
    if (debugOn()) Serial.println(F("[SPELL] goodnight -> sleep"));
    return true;
  }
  if (strstr(text, "安静")) {                        // 安静 → 屏住呼吸 3 秒，谁也别吵
    gHushUntilMs = now + 3000UL;
    soundStop();
    bubbleSet("嘘…", now, 0);
    if (debugOn()) Serial.println(F("[SPELL] hush 3s"));
    return true;
  }
  if (strstr(text, "喜欢你")) {                      // 连续三次喜欢你 → 爱心雨
    if (++gLoveStreak < 3) return false;             // 还没到三次：按普通句子算
    gLoveStreak = 0;
    fxSpawn(FX_HEART, 14, 160, 110, 80, 40);
    soundPlay(SND_UPGRADE, 5);
    enterReact(REACT_POS, "你: 喜欢你", "我也最喜欢你!", REACT_DURATION_MS, now);
    if (debugOn()) Serial.println(F("[SPELL] love rain"));
    return true;
  }
  if (strstr(text, "你好") && !gGreeted) {           // 第一次开机说你好 → 特殊问候
    gGreeted = true;
    fxSpawn(FX_STAR, 5, 160, 105, 45, 25);
    soundPlay(SND_HAPPY);
    enterReact(REACT_POS, "你: 你好", "你好呀! 我叫小芽", REACT_DURATION_MS, now);
    if (debugOn()) Serial.println(F("[SPELL] first hello"));
    return true;
  }
  if (strstr(text, "加油")) {                        // 加油 → 打气（仍然正常喂养）
    fxSpawn(FX_STAR, 8, 160, 105, 60, 30);
    soundPlay(SND_UPGRADE, 2);
    if (debugOn()) Serial.println(F("[SPELL] cheer"));
  }
  return false;
}

// ---- ③ 专注花园：一朵小花 = 4×4 花头 + 3px 茎（逻辑像素）----
static uint8_t flowerColorFor(ToneKind k) {
  switch (k) {
    case TONE_UP:    return PAL_FL_YELLOW;           // 开心 → 暖黄
    case TONE_SHOUT: return PAL_FL_RED;              // 吼叫 → 红
    case TONE_SAD:
    case TONE_NEG:   return PAL_FL_PURPLE;           // 低落 → 紫
    default:         return PAL_FL_WHITE;            // 平静 → 白
  }
}

static void drawFlower(int16_t x, int16_t y, uint8_t kind, uint8_t col) {
  rRectL((int16_t)(x + 1), (int16_t)(y + 4), 1, 3, PAL_STEM);          // 茎
  switch (kind) {
    case 1:                                                          // 郁金香：上沿有缺口
      rRectL(x, (int16_t)(y + 1), 3, 3, col);
      rRectL((int16_t)(x + 1), y, 1, 1, col);
      break;
    case 2:                                                          // 小雏菊：十字
      rRectL((int16_t)(x + 1), y, 1, 4, col);
      rRectL(x, (int16_t)(y + 1), 3, 1, col);
      rRectL((int16_t)(x + 1), (int16_t)(y + 1), 1, 1, PAL_FCENTER);
      break;
    case 3:                                                          // 高个子：茎更长
      rRectL((int16_t)(x + 1), (int16_t)(y + 3), 1, 4, PAL_STEM);
      rRectL(x, y, 3, 3, col);
      rRectL((int16_t)(x + 1), (int16_t)(y + 1), 1, 1, PAL_FCENTER);
      break;
    default:                                                         // 圆花：4×4 圆角
      rRectL((int16_t)(x + 1), y, 2, 4, col);
      rRectL(x, (int16_t)(y + 1), 4, 2, col);
      rRectL((int16_t)(x + 1), (int16_t)(y + 1), 2, 2, PAL_FCENTER);
      break;
  }
}

static void drawGarden() {
  uint8_t n = gardenCount();
  for (uint8_t i = 0; i < n; i++) {
    const GardenFlower &f = gardenGet(i);
    drawFlower(f.x, f.y, f.kind, f.col);
  }
}

// ---- ⑤ 生态缸待机：很久没互动 → 退成慢节奏摆件 ----
static void drawSnail(int16_t x, int16_t y) {
  if (x < -50) return;
  rRectL((int16_t)(x + 1), y, 3, 3, PAL_POT_LIGHT);                   // 壳
  rRectL((int16_t)(x + 2), (int16_t)(y + 1), 1, 1, PAL_POT_DARK);    // 壳纹
  rRectL(x, (int16_t)(y + 3), 6, 1, PAL_STEM_DARK);                   // 身体
  rRectL((int16_t)(x + 5), (int16_t)(y + 2), 1, 1, PAL_STEM_DARK);    // 触角
}

// 任何互动都会调用：刷新计时；如果正在生态缸里，立刻退出
static void noteInteract(uint32_t now) {
  gLastInteractMs = now;
  if (gEcoMode) {
    gEcoMode = false;
    gSnailX = -99;
    rendererMarkAllDirty();
    if (debugOn()) Serial.println(F("[ECO] exit by interaction"));
  }
}

static void ecoUpdate(uint32_t now) {
  // 番茄钟运行中不进入生态缸，避免把顶部倒计时与专注伴读界面藏掉
  bool idle = (gMode == APP_IDLE) && (gApp == APPID_FEED) && !pomoIsActive();
  if (!gEcoMode) {
    if (idle && (uint32_t)(now - gLastInteractMs) >= ECO_IDLE_MS) {
      gEcoMode = true;
      gEcoEnterMs = now;
      gSnailStartMs = now + 4000UL;                 // 进来 4 秒后蜗牛才出发
      gSnailX = -99;
      rendererMarkAllDirty();
      if (debugOn()) Serial.println(F("[ECO] enter"));
    }
    return;
  }
  // 蜗牛：每 ECO_SNAIL_PERIOD_MS 爬过一次（爬 25 秒走完 150px，其余时间不在画面里）
  // 注意：gSnailStartMs 可能还没到（进入生态缸后先安静 4 秒），无符号相减会下溢成巨大值，
  // 所以先判断符号再算差值。
  uint32_t t = ((int32_t)(now - gSnailStartMs) > 0) ? (uint32_t)(now - gSnailStartMs) : 0UL;
  bool waiting = ((int32_t)(now - gSnailStartMs) <= 0);      // 还没到出发时刻：蜗牛不在画面里
  if (!waiting && t >= ECO_SNAIL_PERIOD_MS) {
    gSnailStartMs = now;
    t = 0;
  }
  int16_t nx = (!waiting && t < 25000UL) ? (int16_t)(-8 + (int32_t)(t / 1000UL) * ECO_SNAIL_SPEED_PX) : -99;
  if ((nx > -50) != (gSnailX > -50) && debugOn()) {
    Serial.print(F("[ECO] snail ")); Serial.println(nx > -50 ? F("enter") : F("leave"));
  }
  if (nx != gSnailX) {
    if (gSnailX > -50) rendererMarkDirty((int16_t)(gSnailX - 1), 91, 9, 7);
    gSnailX = nx;
    if (gSnailX > -50) rendererMarkDirty((int16_t)(gSnailX - 1), 91, 9, 7);
  }
}

static void appDrawScene() {
  const PetStats &s = petGetStats();

  // 1) 氛围：白天云 + 蝴蝶，夜晚闪烁星星 + 萤火虫
  ambientDraw();

  // 1b) 专注花园：画在植物之前，花盆会挡住它（显得花在盆后面）
  drawGarden();

  // 2) 地面抖动阴影（3 行：实心 → 50% → 25%）；植物离地越高阴影越窄（弹跳/举高时的立体感）
  static const uint8_t SH_HW[3] = {16, 18, 14};
  static const uint8_t SH_LV[3] = {16, 8, 4};
  int16_t lift = (int16_t)(-lroundf(gBounceY + gFloatY));   // 离地高度（逻辑像素，≥0）
  if (lift < 0) lift = 0;
  if (lift > 10) lift = 10;
  for (uint8_t i = 0; i < 3; i++) {
    int16_t hw = (int16_t)(SH_HW[i] - lift / 2);
    if (hw < 5) hw = 5;
    rDitherL((int16_t)(gPlantBaseX + gPlantOffX + 24 - hw), (int16_t)(UI_SHADOW_Y + i),
             (int16_t)(hw * 2), 1, PAL_SHADOW, SH_LV[i]);
  }

  // 3) 植物主精灵（48×48 逻辑像素 = 屏幕 96×96）
  //    shear=倾斜剪切；rot180=倒立；角色整体有位移/倾角时改走旋转绘制（绕盆底中心）
  int16_t spX = (int16_t)(gPlantBaseX + gPlantOffX);
  int16_t spY = (int16_t)(UI_PLANT_Y + gPlantOffY);
  if (gPlantRot180) {
    rSprite(gPlantStage, gPlantFrame, spX, spY, gPlantShear, true);
  } else if (gBodyDegInt != 0 || gSpinDeg != 0.0f) {
    rSpriteRot(gPlantStage, gPlantFrame, spX, spY, gBodyDeg + gSpinDeg, gPlantShear);
  } else {
    rSprite(gPlantStage, gPlantFrame, spX, spY, gPlantShear, false);
  }

  // 4) 粒子特效
  fxDraw();

  // 4b) 生态缸：只留世界 + 植物 + 蜗牛，隐藏 HUD / 气泡 / 面板
  if (gEcoMode) {
    drawSnail(gSnailX, 92);
    return;
  }

  // 5) HUD 左胶囊：阶段图标 + 阶段名 + LV + 5 格进度
  rPillL(UI_HUD_L_X, UI_HUD_L_Y, UI_HUD_L_W, UI_HUD_H, PAL_HUD_BG, PAL_HUD_BORDER, PAL_HUD_BG_HI);
  rAsset((uint8_t)(ASSET_STAGE0 + s.stage), (int16_t)(UI_HUD_L_X + 2), (int16_t)(UI_HUD_L_Y + 2));
  rText(petStageName(s.stage), (int16_t)((UI_HUD_L_X + 19) * 2), (int16_t)((UI_HUD_L_Y + 1) * 2), 1, PAL_TEXT);
  char lv[8];
  snprintf(lv, sizeof(lv), "LV%u", (unsigned)(s.stage + 1));
  rText(lv, (int16_t)((UI_HUD_L_X + 37) * 2), (int16_t)((UI_HUD_L_Y + 4) * 2), 1, PAL_TEXT);
  for (uint8_t i = 0; i < 5; i++) {
    rRectL((int16_t)(UI_HUD_L_X + 20 + i * 5), (int16_t)(UI_HUD_L_Y + 17), 4, 2,
           (i < gGrowthCells) ? PAL_GAUGE_WATER : PAL_GAUGE_SLOT);
  }

  // 6) HUD 右胶囊：水分条 + 心情条（10 段；夜晚低电量用闪烁提示）
  rPillL(UI_HUD_R_X, UI_HUD_L_Y, UI_HUD_R_W, UI_HUD_H, PAL_HUD_BG, PAL_HUD_BORDER, PAL_HUD_BG_HI);
  rAsset(ASSET_HUD_DROP, (int16_t)(UI_HUD_R_X + 3), (int16_t)(UI_HUD_L_Y + 3));
  rAsset(ASSET_HUD_HEART, (int16_t)(UI_HUD_R_X + 3), (int16_t)(UI_HUD_L_Y + 12));
  for (uint8_t row = 0; row < 2; row++) {
    uint8_t val = (row == 0) ? s.water : s.mood;
    uint8_t col = (row == 0) ? PAL_GAUGE_WATER : PAL_GAUGE_MOOD;
    uint8_t hi = (row == 0) ? PAL_GAUGE_WATER_HI : PAL_GAUGE_MOOD_HI;
    uint8_t filled = (uint8_t)((val + 5) / 10);
    bool low = (val <= 20);
    for (uint8_t i = 0; i < 10; i++) {
      int16_t x = (int16_t)(UI_HUD_R_X + 11 + i * 8);
      int16_t y = (int16_t)(UI_HUD_L_Y + 3 + row * 9);
      if (i < filled) {
        if (low && gWorldNight && gLowBlink) {
          rRectL(x, y, 7, 6, PAL_GAUGE_SLOT);
        } else {
          rRectL(x, y, 7, 6, low ? PAL_METER_RED : col);
          rRectL(x, y, 7, 1, hi);
        }
      } else {
        rRectL(x, y, 7, 6, PAL_GAUGE_SLOT);
      }
    }
  }

  // 7) 第二行：聆听时显示音量条；否则左侧精简心情/番茄倒计时，右侧精简昼夜与静音徽章（移除工程师味 OFFLINE，还天空呼吸感）
  if (gMode == APP_LISTENING) {
    rPillL(UI_METER_X, UI_TAG_Y, UI_METER_W, UI_TAG_H, PAL_HUD_BG, PAL_HUD_BORDER, PAL_HUD_BG_HI);
    uint8_t lit = (uint8_t)((gLastListenLevel + 1) / 2);   // 0..24 格 → 0..12 段
    for (uint8_t i = 0; i < 12; i++) {
      uint8_t col = (i < 8) ? PAL_METER_GREEN : ((i < 11) ? PAL_METER_YELLOW : PAL_METER_RED);
      rRectL((int16_t)(UI_METER_X + 5 + i * 6), (int16_t)(UI_TAG_Y + 3), 5, 5, (i < lit) ? col : PAL_GAUGE_SLOT);
    }
  } else {
    char label[24];
    uint8_t dotCol = 0;
    if (pomoIsActive()) {
      const PomoState &p = pomoGet();
      char tb[10];
      pomoFormat(tb, sizeof(tb));
      if (p.distractMs > 0) {
        snprintf(label, sizeof(label), "ALERT %s", tb);
        dotCol = PAL_METER_RED;
      } else if (p.phase == POMO_FOCUS) {
        snprintf(label, sizeof(label), "FOCUS %s", tb);
        dotCol = PAL_GAUGE_WATER;
      } else if (p.phase == POMO_BREAK) {
        snprintf(label, sizeof(label), "BREAK %s", tb);
        dotCol = p.longBreak ? PAL_STAR : PAL_METER_GREEN;
      } else {
        snprintf(label, sizeof(label), "PAUSE %s", tb);
        dotCol = PAL_STAR;
      }
    } else {
      // 去掉冗余的 "MOOD " 前缀，胶囊减宽近一半，不再裁切左侧云朵
      snprintf(label, sizeof(label), "%s", petMoodName(gMoodState));
      dotCol = (gMoodState == MOOD_HAPPY) ? PAL_METER_GREEN
             : (gMoodState == MOOD_SAD) ? PAL_METER_RED
             : (gMoodState == MOOD_THIRSTY) ? PAL_GAUGE_WATER : PAL_TEXT_DIM;
    }
    int16_t extra = dotCol ? 5 : 0;
    int16_t wtxt = (int16_t)(rTextWidth(label, 1) / 2);
    rPillL(3, UI_TAG_Y, (int16_t)(wtxt + 6 + extra), UI_TAG_H, PAL_HUD_BG, PAL_HUD_BORDER, PAL_HUD_BG_HI);
    if (dotCol) rRectL(6, (int16_t)(UI_TAG_Y + 4), 3, 3, dotCol);   // 状态色点指示
    rText(label, (int16_t)(12 + extra * 2), (int16_t)((UI_TAG_Y + 2) * 2), 1, PAL_TEXT);

    // 右上迷你昼夜/静音徽章：不再显示 OFFLINE，避免挡住太阳光晕
    bool muted = soundIsMuted();
    int16_t rw = muted ? 20 : 13;
    int16_t rx = (int16_t)(157 - rw);
    rPillL(rx, UI_TAG_Y, rw, UI_TAG_H, PAL_HUD_BG, PAL_HUD_BORDER, PAL_HUD_BG_HI);
    if (muted) rText("M", (int16_t)((rx + 3) * 2), (int16_t)((UI_TAG_Y + 2) * 2), 1, PAL_TEXT_DIM);
    rAsset(gWorldNight ? ASSET_HUD_MOON : ASSET_HUD_SUN, (int16_t)(157 - 10), (int16_t)(UI_TAG_Y + 2));
  }

  // 8) 底部气泡（白底 + 立体内底边 + 追踪植物的小尾巴 + 单行垂直居中 + 右下角闪烁小三角）
  rPillL(UI_BUBBLE_X, UI_BUBBLE_Y, UI_BUBBLE_W, UI_BUBBLE_H, PAL_BUBBLE_BG, PAL_BUBBLE_BORDER, -1);
  if (!gWorldNight) {
    // 白天加 1px 淡蓝灰内底影，打造复古掌机 RPG 对话框质感
    rRectL((int16_t)(UI_BUBBLE_X + 2), (int16_t)(UI_BUBBLE_Y + UI_BUBBLE_H - 2),
           (int16_t)(UI_BUBBLE_W - 4), 1, PAL_CLOUD_SH);
  }
  int16_t tailX = (int16_t)(gPlantBaseX + gPlantOffX + 20);
  if (tailX < UI_BUBBLE_X + 8) tailX = (int16_t)(UI_BUBBLE_X + 8);
  if (tailX > UI_BUBBLE_X + UI_BUBBLE_W - 14) tailX = (int16_t)(UI_BUBBLE_X + UI_BUBBLE_W - 14);
  rRectL(tailX, (int16_t)(UI_BUBBLE_Y - 3), 5, 3, PAL_BUBBLE_BORDER);
  rRectL((int16_t)(tailX + 1), (int16_t)(UI_BUBBLE_Y - 2), 3, 2, PAL_BUBBLE_BG);
  rRectL(tailX, UI_BUBBLE_Y, 5, 1, PAL_BUBBLE_BG);
  if (gBubbleText[0]) {
    // 单行自动垂直居中，避免大块空白；两行靠上紧凑排布
    bool oneLine = (rTextWidth(gBubbleText, 2) <= 272);
    int16_t bty = oneLine ? (int16_t)((UI_BUBBLE_Y + 2) * 2 + 8) : (int16_t)((UI_BUBBLE_Y + 2) * 2 + 1);
    rTextWrapped(gBubbleText, 20, bty, 276, 19, 2, PAL_OUTLINE, gBubbleReveal, 2);
    // 打字机播完后在右下角显示轻跳像素小三角 ▼
    if (gBubbleReveal < 0) {
      int16_t tx = (int16_t)(UI_BUBBLE_X + UI_BUBBLE_W - 7);
      int16_t ty = (int16_t)(UI_BUBBLE_Y + UI_BUBBLE_H - 5 + (gBubbleCaretBob ? 1 : 0));
      rRectL(tx, ty, 3, 1, PAL_BUBBLE_BORDER);
      rRectL((int16_t)(tx + 1), (int16_t)(ty + 1), 1, 1, PAL_BUBBLE_BORDER);
    }
  }

  // 9) 功能面板（菜单 / 番茄钟 / 闹钟 / 采样室）盖在最上层
  panelDraw(gSceneNow);
}

// FNV-1a 哈希：把若干字段揉成一个签名，用于判断「内容是否变了」
static uint32_t sigMix(uint32_t h, uint32_t v) { return (h ^ v) * 16777619UL; }

// 渲染节拍：推进氛围/粒子、选定植物姿态、登记脏区（实际绘制由 rendererCommit 按块回调 appDrawScene）
static void appRender(uint32_t now) {
  rendererBeginFrame();
  gSceneNow = now;
  const PetStats &s = petGetStats();

  // 1) 推进氛围与粒子（同时登记脏区）
  ambientUpdate(now);
  // 粒子重力场：设备往哪边倾斜，飘着的粒子就往哪边滑（水平时为 0，粒子按原设计飘）。
  // 只用水平轴：tiltX 的手性已经实机校准过；垂直轴方向没有实测依据，暂不接入。
  fxSetGravity(sensorsTiltX() * (float)FX_GRAV_PX, 0.0f);
  fxUpdate(now);

  // 2) 昼夜模式：自动跟随光敏（暗=夜），或由 `sim mode` 强制；切换时 Bayer 溶解过渡
  //    施密特触发器 + 最短停留：光敏读数在阈值附近抖动时不能来回切。
  //    实测踩坑：只用一个阈值时，暗光环境下 20 秒切了 71 次，屏幕在彩色/黑白之间闪，帧率掉到 10。
  bool wantNight;
  if (gWorldOverride == 2) wantNight = true;
  else if (gWorldOverride == 1) wantNight = false;
  else if (rendererNight()) wantNight = !sensorsLightIsBright();   // 已经是夜里：要明显变亮才回白天
  else wantNight = sensorsLightIsDark();                           // 白天：明显变暗才进夜里
  if (wantNight != rendererNight()) {
    if ((uint32_t)(now - gLastModeSwitchMs) < MODE_MIN_DWELL_MS) {
      wantNight = rendererNight();                                 // 刚切过：先稳住，别来回抖
    } else {
      gLastModeSwitchMs = now;
      rendererSetNight(wantNight, true);
      gWorldNight = wantNight;
      if (debugOn()) {
        Serial.print(F("[MODE] night=")); Serial.print(wantNight ? 1 : 0);
        Serial.print(F(" override=")); Serial.println(gWorldOverride);
      }
    }
  }

  // 3) 植物姿态（帧序：0 中心 1 左摇 2 右摇 3 眨眼 4 入场 5/6/7 耷拉）
  uint32_t elapsed = now - gModeStartMs;
  uint8_t frame = 0;
  int16_t yoff = 0, xoff = 0;
  if (gMode == APP_UPGRADE) {
    // 升级：入场拉伸帧 + 上抛回落 + 轻微左右摇
    frame = 4;
    if (elapsed < 380) {
      float t = (float)elapsed / 380.0f;
      yoff = -(int16_t)(5.0f * t);
    } else if (elapsed < 760) {
      float t = (float)(elapsed - 380) / 380.0f;
      yoff = -(int16_t)(5.0f * (1.0f - t));
    } else {
      yoff = ((elapsed / 180) % 2 == 0) ? -1 : 0;
    }
    uint32_t p = (elapsed / 120) % 4;
    xoff = (p == 1) ? -1 : ((p == 3) ? 1 : 0);
  } else if (gMode == APP_REACT && gReactKind == REACT_POS) {
    // 开心：520ms 周期弹跳 + 快速左右摆动
    float phase = (float)(elapsed % 520) / 520.0f;
    yoff = -(int16_t)(4.0f * fabsf(sinf(phase * PI)));
    uint8_t p = (uint8_t)((elapsed / 110) % 3);
    frame = (p == 0) ? 1 : ((p == 1) ? 0 : 2);
  } else if (gMode == APP_REACT && gReactKind == REACT_NEG) {
    // 难过：强制耷拉帧 + 轻微颤抖
    frame = (uint8_t)(4 + petDroopLevel(now));
    yoff = 1;
    xoff = ((elapsed / 130) % 2 == 0) ? -1 : 1;
  } else if (gMode == APP_SLEEP) {
    // 睡觉：闭眼帧 + 缓慢呼吸起伏（配合 Zzz 粒子与晚安气泡）
    frame = 3;
    yoff = (int16_t)((now / 1500) % 2);
  } else {
    // 待机/聆听/识别/中性反应：按番茄伴读状态、萎蔫等级或呼吸摇曳选帧
    uint8_t droop = petDroopLevel(now);
    const PomoState &pm = pomoGet();
    if ((int32_t)(gHushUntilMs - now) > 0) {
      frame = 0;                                // 「安静」咒语：屏住呼吸，一动不动
    } else if (pm.distractMs > 0) {
      // 专注分心惩罚：植物惊讶皱眉并轻微抖动，直觉反馈「别晃我」
      frame = FRAME_SURPRISE;
      xoff = ((now / 110) % 2 == 0) ? -1 : 1;
    } else if (pm.phase == POMO_FOCUS && droop == 0) {
      // 专注伴读：柔和慢节奏呼吸（动作幅度更安静，不分散注意力）
      uint32_t p = now % 5600;
      frame = (p < 4600) ? 0 : ((p < 5100) ? 1 : 2);
      yoff = ((now / 1800) % 2 == 0) ? 0 : -1;
      if ((now % 7600) < 150) frame = 3;
    } else if (droop > 0) {
      frame = (uint8_t)(4 + droop);
      yoff = (int16_t)((now / 1400) % 2);            // 缓慢下沉 1px 的虚弱感
    } else {
      uint32_t p = (now + 300) % 2800;
      if (p < 900) frame = 0;
      else if (p < 1400) frame = 1;
      else if (p < 2300) frame = 0;
      else frame = 2;
      yoff = ((now / 1200) % 2 == 0) ? 0 : -1;       // 呼吸起伏 1px
      if ((now % 5200) < 170) frame = 3;             // 每 5.2 秒眨一次眼
    }
  }
  if (frame >= ART_SPRITE_FRAMES) frame = 0;

  // 3b) 体感物理：摆动 / 弹跳 / 上浮，并叠加到姿态上
  physicsUpdate(now);
  yoff = (int16_t)(yoff + (int16_t)lroundf(gBounceY + gFloatY));
  // 表情帧（眩晕/笑/惊/害羞）在有效期内覆盖姿态；升级动画期间不覆盖
  if (gExprFrame != 0) {
    if ((int32_t)(gExprUntilMs - now) > 0) {
      if (gMode != APP_UPGRADE) frame = gExprFrame;
    } else {
      gExprFrame = 0;
    }
  }
  // 3c) 植物语学舌实时嘴型同步：每个音节发声瞬间张嘴/轻蹦，音节气口闭嘴回落（动森/瓦力感）
  if (gMimicTalking) {
    if (!soundIsPlaying() || gMode == APP_UPGRADE) {
      gMimicTalking = false;
    } else if (soundIsToneOn()) {
      if (gMimicStyle == 2) { frame = FRAME_SURPRISE; yoff = (int16_t)(yoff - 1); }
      else if (gMimicStyle == 3) { frame = FRAME_SHY; }
      else { frame = 4; yoff = (int16_t)(yoff - 2); }   // 4=开心张嘴帧 + 轻快点头
    } else {
      frame = 0;                                        // 音节间气口合嘴，节奏感清晰
    }
  }
  // 剪切量 = 弹簧位置取整（限幅 ±10）；倒立由传感器状态决定；疑问学舌时微微歪头
  int8_t shear = (int8_t)lroundf(gSwayPos);
  if (gMimicTalking && gMimicStyle == 1) shear = (int8_t)(shear + 2);
  if (shear > 10) shear = 10;
  if (shear < -10) shear = -10;
  bool rot180 = sensorsIsFlipped();
  // 视差：倾斜时天空反向平移（云/蝴蝶/星星/萤火虫）
  int8_t par = (int8_t)lroundf(sensorsTiltX() * (float)TILT_PARALLAX_PX * TILT_SWAY_SIGN_RUNTIME);
  if (par != gParallaxX) {
    gParallaxX = par;
    ambientSetParallax(par);
  }

  // 角色整体的位移与倾角（倾斜重力/摇晃冲量驱动），一并纳入姿态
  int16_t bodyX = (int16_t)lroundf(gBodyX);
  int16_t bodyDeg = (int16_t)lroundf(gBodyDeg);
  xoff = (int16_t)(xoff + bodyX);
  // 绕盆底中心旋转时，盆底较低的那个角会陷进地面 14·|sin(deg)| 像素；
  // 整体抬起同样高度，让花盆「用一只角撑着地」，而不是穿进土里
  if (bodyDeg != 0) {
    float sdeg = sinf(gBodyDeg * 0.01745329252f);
    yoff = (int16_t)(yoff - (int16_t)lroundf(14.0f * fabsf(sdeg)));
  }

  if (frame != gPlantFrame || s.stage != gPlantStage || xoff != gPlantOffX || yoff != gPlantOffY ||
      shear != gPlantShear || rot180 != gPlantRot180 || bodyDeg != gBodyDegInt) {
    // 脏区：分别登记「旧姿态」和「新姿态」的旋转包围盒（两个矩形，不合并成大包围盒），
    // 剪切量再向外扩 |shear|+2；这样角色滑到边框时不会把整屏都标脏。
    int16_t spad = (int16_t)(max(abs((int)shear), abs((int)gPlantShear)) + 2);
    int16_t ax0, ay0, ax1, ay1, bx0, by0, bx1, by1;
    rSpriteRotBounds((int16_t)(gPlantBaseX + gPlantOffX), (int16_t)(UI_PLANT_Y + gPlantOffY),
                     (float)gBodyDegInt, &ax0, &ay0, &ax1, &ay1);
    rSpriteRotBounds((int16_t)(gPlantBaseX + xoff), (int16_t)(UI_PLANT_Y + yoff),
                     gBodyDeg, &bx0, &by0, &bx1, &by1);
    // 合并成一个包围盒：单帧位移远小于精灵宽度时，合并后的面积比两块分开更小、切的块也更少
    int16_t ux0 = (int16_t)(min(ax0, bx0) - spad), uy0 = min(ay0, by0);
    int16_t ux1 = (int16_t)(max(ax1, bx1) + spad), uy1 = max(ay1, by1);
    rendererMarkDirty(ux0, uy0, (int16_t)(ux1 - ux0 + 1), (int16_t)(uy1 - uy0 + 1));
    gPlantFrame = frame;
    gPlantStage = s.stage;
    gPlantOffX = xoff;
    gPlantOffY = yoff;
    gPlantShear = shear;
    gPlantRot180 = rot180;
    gBodyXInt = bodyX;
    gBodyDegInt = bodyDeg;
  }

  // 4) 气泡打字机：按每字毫秒数计算已显示字符数；只重合成新增的字（换句时整块重合成）
  int16_t reveal = -1;
  if (gBubbleCharMs > 0) {
    uint32_t el = now - gBubbleStartMs;
    uint32_t chars = 1 + el / (uint32_t)gBubbleCharMs;
    int16_t total = (int16_t)utf8CharCount(gBubbleText);
    if (chars < (uint32_t)total) reveal = (int16_t)chars;
  }
  gBubbleReveal = reveal;
  uint32_t textSig = 2166136261UL;
  for (int i = 0; gBubbleText[i] && i < (int)sizeof(gBubbleText); i++) {
    textSig = sigMix(textSig, (uint8_t)gBubbleText[i]);
  }
  if (!gBubbleSigValid || textSig != gBubbleTextSig) {
    rendererMarkDirty(UI_BUBBLE_X, (int16_t)(UI_BUBBLE_Y - 3), UI_BUBBLE_W, (int16_t)(UI_BUBBLE_H + 3));
    gBubbleTextSig = textSig;
    gBubbleSigValid = true;
    gBubbleLastReveal = reveal;
  } else if (reveal != gBubbleLastReveal) {
    int16_t fromN = (gBubbleLastReveal < 0) ? 0 : gBubbleLastReveal;
    int16_t toN = (reveal < 0) ? (int16_t)utf8CharCount(gBubbleText) : reveal;
    bool oneLine = (rTextWidth(gBubbleText, 2) <= 272);
    int16_t bty = oneLine ? (int16_t)((UI_BUBBLE_Y + 2) * 2 + 8) : (int16_t)((UI_BUBBLE_Y + 2) * 2 + 1);
    int16_t lx = 0, ly = 0, lw = 0, lh = 0;
    if (toN > fromN) {
      rTextWrappedSpan(gBubbleText, 20, bty, 276, 19, 2, fromN, toN,
                       &lx, &ly, &lw, &lh);
    }
    if (lw > 0 && lh > 0) rendererMarkDirty(lx, ly, lw, lh);
    else rendererMarkDirty(UI_BUBBLE_X, (int16_t)(UI_BUBBLE_Y - 3), UI_BUBBLE_W, (int16_t)(UI_BUBBLE_H + 3));
    gBubbleLastReveal = reveal;
  }
  // 气泡右下角小三角 600ms 轻跳 + 小尾巴追踪植物位移（只标局部小脏区）
  bool bob = ((now / 600) & 1) != 0;
  if (gBubbleReveal < 0 && gBubbleText[0] && bob != gBubbleCaretBob) {
    gBubbleCaretBob = bob;
    rendererMarkDirty((int16_t)(UI_BUBBLE_X + UI_BUBBLE_W - 8), (int16_t)(UI_BUBBLE_Y + UI_BUBBLE_H - 6), 5, 5);
  }
  int16_t curTailX = (int16_t)(gPlantBaseX + gPlantOffX + 20);
  if (curTailX < UI_BUBBLE_X + 8) curTailX = (int16_t)(UI_BUBBLE_X + 8);
  if (curTailX > UI_BUBBLE_X + UI_BUBBLE_W - 14) curTailX = (int16_t)(UI_BUBBLE_X + UI_BUBBLE_W - 14);
  if (curTailX != gLastTailX) {
    if (gLastTailX > -50) rendererMarkDirty((int16_t)(gLastTailX - 1), (int16_t)(UI_BUBBLE_Y - 3), 7, 4);
    rendererMarkDirty((int16_t)(curTailX - 1), (int16_t)(UI_BUBBLE_Y - 3), 7, 4);
    gLastTailX = curTailX;
  }

  // 4b) 功能面板：内容签名变了才把这块标脏
  if (gApp != APPID_FEED) {
    uint32_t psig = panelSignature(now);
    if (!gPanelSigValid || psig != gPanelSig) {
      rendererMarkDirty(PANEL_X, PANEL_Y, PANEL_W, PANEL_H);
      gPanelSig = psig;
      gPanelSigValid = true;
    }
  } else {
    gPanelSigValid = false;
  }

  // 5) HUD 派生量 + 精细签名：顶栏胶囊 / 第二行标签 / 音量条各自独立登记脏区
  gMoodState = petMoodState(now);
  applyMoodLook(now);                          // 心情调色板：心情变了才整屏重画

  // 画圈旋风：整株绕盆底转 360°（smoothstep 缓入缓出），转完归零
  if (gSpinning) {
    uint32_t el = now - gSpinStartMs;
    if (el >= SPIN_MS) {
      gSpinning = false;
      gSpinDeg = 0.0f;
    } else {
      float k = (float)el / (float)SPIN_MS;
      gSpinDeg = 360.0f * (k * k * (3.0f - 2.0f * k));
    }
    rendererMarkAllDirty();                    // 整株在转：直接整屏重画，省得算旋转包围盒
  }
  gGrowthCells = (s.growth >= GROWTH_MAX) ? 5 : (uint8_t)(s.growth % GROWTH_PER_LEVEL);
  gLowBlink = ((s.water <= 20) || (s.mood <= 20)) && (((now / 300) & 1) != 0);

  uint32_t hudSig = 2166136261UL;
  hudSig = sigMix(hudSig, s.stage);
  hudSig = sigMix(hudSig, s.water);
  hudSig = sigMix(hudSig, s.mood);
  hudSig = sigMix(hudSig, gGrowthCells);
  hudSig = sigMix(hudSig, (uint32_t)rendererNight());
  hudSig = sigMix(hudSig, (uint32_t)gLowBlink);
  if (!gHudSigValid || hudSig != gHudSig) {
    rendererMarkDirty(UI_HUD_L_X, UI_HUD_L_Y, UI_HUD_L_W, UI_HUD_H);
    rendererMarkDirty(UI_HUD_R_X, UI_HUD_L_Y, UI_HUD_R_W, UI_HUD_H);
    gHudSig = hudSig;
    gHudSigValid = true;
  }

  bool listening = (gMode == APP_LISTENING);
  uint32_t tagSig = 2166136261UL;
  tagSig = sigMix(tagSig, (uint32_t)gMoodState);
  tagSig = sigMix(tagSig, (uint32_t)listening);
  tagSig = sigMix(tagSig, (uint32_t)rendererNight());
  tagSig = sigMix(tagSig, soundIsMuted() ? 1UL : 0UL);
  if (pomoIsActive()) {
    const PomoState &p = pomoGet();
    tagSig = sigMix(tagSig, (uint32_t)p.phase);
    tagSig = sigMix(tagSig, (p.remainMs + 999UL) / 1000UL);
    tagSig = sigMix(tagSig, (p.distractMs > 0) ? 1UL : 0UL);
  }
  if (!gTagSigValid || tagSig != gTagSig) {
    rendererMarkDirty(0, (int16_t)(UI_TAG_Y - 1), 160, (int16_t)(UI_TAG_H + 2));
    gTagSig = tagSig;
    gTagSigValid = true;
    gMeterLevel = 0xFF;
  }
  if (listening) {
    uint8_t lv = (uint8_t)((gLastListenLevel + 1) / 2);
    if (lv != gMeterLevel) {
      rendererMarkDirty(UI_METER_X, UI_TAG_Y, UI_METER_W, UI_TAG_H);
      gMeterLevel = lv;
    }
  }
}

// =====================================================================
// setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && (uint32_t)(millis() - t0) < 1500) {}
  if (debugOn()) {
    Serial.println();
    Serial.println(F("=== EmotionPlant v1.0 (Wio Terminal, offline 1-bit plant pet) ==="));
  }

  buttonsInit();
  sensorsInit();
  // 菜单子功能：先给默认值，再从内部 Flash 读回掉电前的番茄钟档位/成就/用户偏好/花园/家谱
  pomoInit();
  appsLoad();
  kwsInit();
  prosodyInit();
  // 恢复掉电前在 Flash(0x7C200) 保存的个人声音基线，避免每次重启都要重校第一句
  {
    float bf0 = 0, bvar = 0, brate = 0, bloud = 0;
    uint16_t bn = 0;
    if (prefsLoadVoiceBase(bf0, bvar, brate, bloud, bn)) {
      prosodySetBaseline(bf0, bvar, brate, bloud, bn);
    }
  }
  // 读回掉电前教过的个人声纹模板（没有存档/校验失败返回 0）
  uint8_t restoredTpl = kwsLoadUserTemplates();
  soundInit();
  soundSetMuted(prefsSoundMuted());   // 恢复掉电前保存的静音偏好（连开机提示音也遵守静音）
  gEchoAlways = prefsMimicEnabled();  // 恢复学舌回话偏好（默认开启）
  rendererInit();
  rendererSetScene(appDrawScene);

  // 读档：SD 优先 → 内部 Flash 存档页后备 → 默认值
  PetStats loaded;
  petInitDefaults(loaded);
  storageInit(loaded);
  petSetStats(loaded);
  audioInit();  // 最后启动 8kHz 采样中断，避免干扰 SD 挂载与查表初始化

  uint32_t now = millis();
  petBegin(now);
  gMode = APP_IDLE;
  gModeStartMs = now;
  gLastNeglectMs = now;
  gLastRenderMs = now;
  gLastLogMs = now;
  gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS;
  gPrevDroop = petDroopLevel(now);
  gLastSavedDecayTicks = petGetStats().decayTicks;
  gLastShakeBonusMs = now - SHAKE_BONUS_COOLDOWN_MS;  // 开机即可摇一摇拿首次奖励
  gLastInteractMs = now;                              // 生态缸计时从开机算起
  gLastModeSwitchMs = now;                             // 昼夜模式最短停留从开机算起
  gInheritPending = (lineageCount() > 0);             // 有上一代 → 第一次待机时复述它的记忆

  // C 端首次开机：自动进入 4 页图文新手引导（可随时按 C 跳过）；老用户直接进主界面
  if (!prefsOnboardDone()) {
    gGuidePage = 0;
    gGuideFromBoot = true;
    gApp = APPID_GUIDE;
    gPlantBaseX = (int16_t)PANEL_PLANT_X;
    guideUpdateBubble(0, now);
  } else {
    bubbleSet("按A说说话", now, BUBBLE_CHAR_MS);
  }
  soundPlay(SND_BOOT);  // 开机小旋律（非阻塞音序器）

  // 上电直接进入当前光照对应的模式（不做溶解），首帧整屏重合成
  gWorldNight = sensorsLightIsDark();
  rendererSetNight(gWorldNight, false);
  rendererMarkAllDirty();

  if (debugOn()) {
    Serial.print(F("[BOOT] kwsTemplates=")); Serial.print(kwsBuiltinTemplateCount());
    Serial.print(F(" words=")); Serial.print(kwsWordCount());
    Serial.print(F(" userTplRestored=")); Serial.print(restoredTpl);
    Serial.print(F(" onlineAsr=")); Serial.print(onlineAsrAvailable() ? 1 : 0);
    Serial.print(F(" accel=")); Serial.println(sensorsAccelReady() ? 1 : 0);
    logStatus("BOOT");
  }

  // 首帧立即显示（之后由 loop 按 ANIM_FRAME_MS 节拍刷新）
  appRender(now);
  rendererCommit(now);
}

void loop() {
  uint32_t now = millis();
  soundUpdate(now);
  uint16_t sev = sensorsUpdate(now);       // 体感事件位掩码（16 位：新增画圈/摇篮/三连击）
  if (sev) noteInteract(now);              // 任何体感动作都算互动（生态缸计时）

  // ---------- 0) 串口命令 ----------
  handleSerial(now);
  now = millis();                          // 耗时串口命令后刷新时间戳，避免本帧后续计时失真

  // ---------- 1) 干旱衰减时钟：每帧用 millis() 差值推进，64 位累计 ----------
  {
    uint32_t dt = now - gLastNeglectMs;
    gLastNeglectMs = now;
    uint16_t ticksBefore = petGetStats().decayTicks;
    uint8_t droopBefore = gPrevDroop;
    petAdvanceNeglect(dt, now);
    uint16_t ticksNow = petGetStats().decayTicks;
    uint8_t droopNow = petDroopLevel(now);
    if (ticksNow != ticksBefore) {
      // 运行中自动存档节流：每衰减 SAVE_DECAY_EVERY_TICKS(5) 个 tick 存一次
      uint16_t sinceSaved = (ticksNow >= gLastSavedDecayTicks)
                              ? (uint16_t)(ticksNow - gLastSavedDecayTicks)
                              : (uint16_t)(ticksNow + 1);
      if (sinceSaved >= SAVE_DECAY_EVERY_TICKS) saveNow("DECAY");
      if (debugOn()) {
        Serial.print(F("[DECAY] tick=")); Serial.print(ticksNow);
        Serial.print(F(" water=")); Serial.print(petGetStats().water);
        Serial.print(F(" mood=")); Serial.print(petGetStats().mood);
        Serial.print(F(" droop=")); Serial.println(droopNow);
      }
    }
    // 刚进入更严重的萎蔫：掉落叶子粒子 + 待机时冒出求救台词
    if (droopNow > droopBefore) {
      if (gMode == APP_IDLE) {
        fxSpawn(FX_LEAF, 2, 160, 110, 34, 18);
        if (droopNow >= 2) bubbleSet("好渴…给我一点夸奖吧", now, BUBBLE_CHAR_MS);
        else bubbleSet("好久没人夸我了…", now, BUBBLE_CHAR_MS);
      }
    }
    gPrevDroop = droopNow;
  }

  // ---------- 2) 按键 ----------
  bool keyA = buttonClicked(gBtnA, now);
  bool keyOk = buttonClicked(gBtnOk, now);
  bool keyB = buttonClicked(gBtnB, now);
  bool keyC = buttonClicked(gBtnC, now);
  bool keyUp = buttonClicked(gBtnUp, now);
  bool keyDown = buttonClicked(gBtnDown, now);
  bool keyLeft = buttonClicked(gBtnLeft, now);
  bool keyRight = buttonClicked(gBtnRight, now);
  bool keyConfirm = keyA || keyOk;

  // 串口注入的虚拟按键（无实体按键时的验收手段）：只生效一次
  if (gVirtualKey) {
    switch (gVirtualKey) {
      case 'a': keyA = true; break;
      case 'b': keyB = true; break;
      case 'c': keyC = true; break;
      case 'o': keyOk = true; break;
      case 'u': keyUp = true; break;
      case 'd': keyDown = true; break;
      case 'l': keyLeft = true; break;
      case 'r': keyRight = true; break;
      default: break;
    }
    gVirtualKey = 0;
    keyConfirm = keyA || keyOk;
  }

  if (keyA || keyOk || keyB || keyC || keyUp || keyDown || keyLeft || keyRight) noteInteract(now);

  if (keyC && talkInProgress()) {
    // 正在对话（聆听/识别/反应/升级）：按一下 C 立刻退出，不用连按、不会误判
    abortConversation(now);
    keyA = keyOk = keyB = keyC = keyConfirm = false;
    keyUp = keyDown = keyLeft = keyRight = false;
  } else if (keyConfirm && talkInProgress()) {
    // 对话中按 A/OK：聆听中 = 提前结束并识别；动画中 = 跳过动画
    handleTalkKey(now);
    keyA = keyOk = keyB = keyC = keyConfirm = false;
    keyUp = keyDown = keyLeft = keyRight = false;
  } else if (gApp != APPID_FEED) {
    // 子功能里按键归面板管，不再触发喂养
    appHandleKeys(keyConfirm, keyB, keyC, keyUp, keyDown, keyLeft, keyRight, now);
    keyA = keyOk = keyB = keyC = false;
  } else if (keyC && (gMode == APP_IDLE || gMode == APP_SLEEP)) {
    // 喂养主界面：C 打开功能菜单（原「责备演示」改用串口 sim 你真讨厌）
    // 录音/识别/反应动画期间不响应，避免「一边录音一边切界面」
    if (gMode == APP_SLEEP) wakeUp(now, false);
    appSetApp(APPID_MENU, now);
    keyC = false;
  }

  if (keyA || keyOk) {
    if (gMode == APP_IDLE) {
      startListening(LISTEN_FEED, now);
    } else if (gMode == APP_SLEEP) {
      wakeUp(now, false);
      startListening(LISTEN_FEED, now);
    }
    // 聆听中提前结束 / 对话中退出 → 已在上面的 handleTalkKey() 处理
  }
  // B = 夸奖演示快捷键，C = 责备演示快捷键（仅在待机/睡眠时生效，方便无麦克风环境验收 UI/音效）
  if (keyB) {
    if (gMode == APP_IDLE || gMode == APP_SLEEP) {
      if (gMode == APP_SLEEP) wakeUp(now, false);
      injectSentence("你真漂亮", now);
    }
  }
  // （C 键已改为「打开菜单」；责备演示用串口 `sim 你真讨厌`）

  // ---------- 2a) 生态缸：长期无互动 → 退成慢节奏摆件 ----------
  ecoUpdate(now);

  // 家谱面板：长按 B 满 LINEAGE_HOLD_MS = 移栽归档（开始下一代）
  if (gApp == APPID_LINEAGE) {
    if (digitalRead(gBtnB.pin) == LOW) {
      if (gLineageHoldMs == 0) gLineageHoldMs = now;
      else if ((uint32_t)(now - gLineageHoldMs) >= LINEAGE_HOLD_MS) {
        gLineageHoldMs = 0;
        archiveCurrentPlant(false, now);
      }
    } else {
      gLineageHoldMs = 0;
    }
  } else {
    gLineageHoldMs = 0;
  }

  // ---------- 2b) 番茄钟 ----------
  pomoTick(now);
  appHandleApps(now);
  if (gApp == APPID_SAMPLER || gApp == APPID_CALIB || (gApp == APPID_GUIDE && gGuidePage == 3)) {
    // 采样室 / 声音校准 / 引导第 4 页的实时音量条
    int lvl = (int)(audioLiveRms() / MIC_LIVE_FULL_SCALE);
    if (lvl < 0) lvl = 0;
    if (lvl > 24) lvl = 24;
    gSampleLevel = (uint8_t)lvl;
    gCalibLevel = (uint8_t)lvl;
  }

  // ---------- 3) 体感事件分发（摇晃优先：同一拍里摇+敲只响应摇）----------
  if (sev & SEV_SHAKE) appShake(now, false);
  if (sev & SEV_SHAKE_HARD) appHardShake(now, false);
  // 专注期间被摇 = 分心：倒计时暂停 10 秒，宠物抱怨
  if ((sev & (SEV_SHAKE | SEV_SHAKE_HARD)) && pomoGet().phase == POMO_FOCUS) {
    pomoDistract(now);
    bubbleSet("别晃我 我在专注", now, BUBBLE_CHAR_MS);
  }
  else if (sev & SEV_TRIPLE_TAP) appTripleTap(now, false);
  else if (sev & SEV_DOUBLE_TAP) appTap(now, true, false);
  else if (sev & SEV_TAP) appTap(now, false, false);
  if (sev & SEV_PET) appPet(now, false);         // 同一拍里抚摸优先于摇篮（两者都靠左右倾斜）
  else if (sev & SEV_ROCK) appRock(now, false);
  if (sev & SEV_FLIP) appFlip(now, true, false);
  if (sev & SEV_UNFLIP) appFlip(now, false, false);
  if (sev & SEV_LIFT) appLift(now, false);
  if (sev & SEV_SPIN) appSpin(now, false);
  // 失重结束 = 落地：弹一下
  bool wl = sensorsIsWeightless();
  if (gWasWeightless && !wl) appLand(now);
  gWasWeightless = wl;

  // ---------- 4) 模式状态机 ----------
  switch (gMode) {
    case APP_LISTENING: {
      // 实时音量电平（0..24 格）驱动音量条；录音满 2.4s 或超时 2.7s 自动结束
      float rms = audioLiveRms();
      int lvl = (int)(rms / MIC_LIVE_FULL_SCALE);
      if (lvl < 0) lvl = 0;
      if (lvl > 24) lvl = 24;
      gLastListenLevel = (uint8_t)lvl;
      uint32_t cnt = audioRecordedCount();
      if (cnt >= MIC_MAX_SAMPLES || (uint32_t)(now - gModeStartMs) >= (MIC_RECORD_MS + 300UL)) {
        stopListeningAndProcess(now);
      }
      break;
    }
    case APP_REACT: {
      if (!gReactShowingPet && gReactPhase2Ms != 0 && (int32_t)(now - gReactPhase2Ms) >= 0) {
        gReactShowingPet = true;
        bubbleSet(gPetLine, now, BUBBLE_REPLY_CHAR_MS);
      }
      if ((int32_t)(now - gModeStartMs) >= (int32_t)gReactDurationMs) {
        if (debugOn()) {
          Serial.print(F("[REACT] end kind=")); Serial.print(reactName(gReactKind));
          Serial.print(F(" fps=")); Serial.print(rendererFps(), 1);
          Serial.print(F(" lastCommitUs=")); Serial.print(rendererLastCommitUs());
          Serial.print(F(" maxCommitUs=")); Serial.println(rendererMaxCommitUs());
        }
        gMode = APP_IDLE;
        gModeStartMs = now;
        gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS + (uint32_t)random(0, (long)IDLE_BUBBLE_EXTRA_MS);
      }
      break;
    }
    case APP_UPGRADE: {
      if (!gReactShowingPet && (uint32_t)(now - gModeStartMs) >= UPGRADE_SWAP_MS) {
        gReactShowingPet = true;
        bubbleSet(gUpgradePetLine, now, BUBBLE_REPLY_CHAR_MS);
      }
      if ((int32_t)(now - gModeStartMs) >= (int32_t)UPGRADE_DURATION_MS) {
        if (debugOn()) {
          Serial.print(F("[REACT] end kind=UPGRADE fps=")); Serial.print(rendererFps(), 1);
          Serial.print(F(" lastCommitUs=")); Serial.print(rendererLastCommitUs());
          Serial.print(F(" maxCommitUs=")); Serial.println(rendererMaxCommitUs());
        }
        gMode = APP_IDLE;
        gModeStartMs = now;
        gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS + (uint32_t)random(0, (long)IDLE_BUBBLE_EXTRA_MS);
      }
      break;
    }
    case APP_SLEEP: {
      // 睡眠：定时冒 Zzz 粒子；光敏变亮持续 1.5s 自动醒来
      if ((uint32_t)(now - gLastZzzMs) >= ZZZ_SPAWN_MS) {
        gLastZzzMs = now;
        fxSpawn(FX_ZZZ, 1, 196, 96, 4, 2);
      }
      if (sensorsLightIsBright()) {
        if (gBrightSinceMs == 0) gBrightSinceMs = now;
        else if ((uint32_t)(now - gBrightSinceMs) >= BRIGHT_WAKE_MS) wakeUp(now, true);
      } else {
        gBrightSinceMs = 0;
      }
      break;
    }
    case APP_IDLE: {
      // 1) 光敏：持续暗 2.5 秒 → 合叶打盹
      if (sensorsLightIsDark()) {
        if (gDarkSinceMs == 0) gDarkSinceMs = now;
        else if ((uint32_t)(now - gDarkSinceMs) >= DARK_SLEEP_MS) enterSleep(now);
      } else {
        gDarkSinceMs = 0;
      }
      if (gMode != APP_IDLE) break;  // 刚进入睡眠则不再处理待机台词

      // 2) 待机气泡：到点按上下文挑一句，用打字机逐字显示（生态缸与专注期间不乱蹦闲聊）
      if (!gEcoMode && pomoGet().phase != POMO_FOCUS && (int32_t)(now - gNextIdleBubbleMs) >= 0) {
        const PetStats &s = petGetStats();
        if (pomoGet().phase == POMO_BREAK) {
          bubbleSet("休息一下 喝口水吧", now, BUBBLE_CHAR_MS);
          gNextIdleBubbleMs = now + 18000UL;
          break;
        }
        if (gInheritPending) {                   // 开机第一次：复述上一代留下的记忆
          gInheritPending = false;
          if (lineageCount() > 0) {
            const Ancestor &a = lineageGet(lineageCount() - 1);
            if (a.favWord != 0xFF) {
              char line[96];
              snprintf(line, sizeof(line), "我妈妈爱听「%s」", kwsWordText(a.favWord));
              bubbleSet(line, now, BUBBLE_CHAR_MS);
              gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS + (uint32_t)random(0, (long)IDLE_BUBBLE_EXTRA_MS);
              if (debugOn()) Serial.println(F("[LINEAGE] inherit line shown"));
              break;
            }
          }
        }
        if (s.water <= WATER_THIRSTY_THRESHOLD) {
          bubbleSet("好渴…给我一点夸奖吧", now, BUBBLE_CHAR_MS);
        } else if (s.neglectMs >= 2UL * 3600UL * 1000UL) {
          bubbleSet("别不理我…陪我说说话", now, BUBBLE_CHAR_MS);
        } else if (petDroopLevel(now) >= 2) {
          bubbleSet("好久没人夸我了…", now, BUBBLE_CHAR_MS);
        } else {
          // 白天与夜晚各一组台词（用字均已收录在 16×16 中文点阵子集里）
          static const char *const IDLE_DAY[4] = {"今天也要开心!", "陪我聊聊吧…", "按A说说话", "你好呀"};
          static const char *const IDLE_NIGHT[4] = {"晚安啦", "好安静", "按A说说话", "你好"};
          const char *const *lines = gWorldNight ? IDLE_NIGHT : IDLE_DAY;
          bubbleSet(lines[gIdleBubbleIdx % 4], now, BUBBLE_CHAR_MS);
          gIdleBubbleIdx++;
        }
        gNextIdleBubbleMs = now + IDLE_BUBBLE_MIN_MS + (uint32_t)random(0, (long)IDLE_BUBBLE_EXTRA_MS);
      }
      // 3) 严重枯萎（droop>=2）时定时飘落叶
      if (petDroopLevel(now) >= 2 && (uint32_t)(now - gLastLeafMs) >= LEAF_SPAWN_MS) {
        gLastLeafMs = now;
        fxSpawn(FX_LEAF, 1, 160, 112, 34, 18);
      }
      break;
    }
    default:
      break;
  }

  // ---------- 5) 渲染节拍：每 ANIM_FRAME_MS(50ms) 重建并脏矩形推屏 ----------
  if ((uint32_t)(now - gLastRenderMs) >= ANIM_FRAME_MS) {
    gLastRenderMs = now;
    appRender(now);
    rendererCommit(now);
  }

  // ---------- 6) 周期调试日志（当前状态、情绪/水分/成长值等） ----------
#if DEBUG_LOG
  if ((uint32_t)(now - gLastLogMs) >= LOG_PERIOD_MS) {
    gLastLogMs = now;
    logStatus("PERIODIC");
  }
#endif
}