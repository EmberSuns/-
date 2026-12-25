// =====================================================================
// config.h —— 「黑白像素风 · 情绪喂养植物赛博宠物」集中参数表
// ---------------------------------------------------------------------
// 所有可调数值、阈值、时序都集中在这里：
//   · 想调游戏手感（每次正面加多少水、6 小时宽限、升级门槛）→ 改本文件
//   · 其他 .cpp 只引用宏，不散落魔法数字
// =====================================================================
#ifndef CONFIG_H
#define CONFIG_H

#include <Arduino.h>

// ---------------------------------------------------------------------
// 1. 编译开关
// ---------------------------------------------------------------------
// 串口调试日志：1=打开（每 5 秒及关键事件打印状态/情绪分/水分/成长值），0=关闭
#ifndef DEBUG_LOG
#define DEBUG_LOG 1
#endif

// 可选 Wi-Fi 在线 ASR 增强：默认 0（完全离线，满足断网验收）。
// 设为 1 时 online_asr.cpp 会尝试调用 rpcWiFi + HTTP ASR；当前构建不依赖任何网络库。
#ifndef ENABLE_ONLINE_ASR
#define ENABLE_ONLINE_ASR 0
#endif

// 在线 ASR 单次请求超时：超过 3 秒立即放弃并降级回离线 KWS（毫秒）
#define ONLINE_ASR_TIMEOUT_MS 3000UL

// ---------------------------------------------------------------------
// 2. 音频与识别参数
// ---------------------------------------------------------------------
#define MIC_SAMPLE_RATE       8000       // 麦克风采样率（TC3 定时 8kHz）
#define MIC_RECORD_MS         2400       // 每次聆听录音 2.4 秒（2~3 秒要求）
#define MIC_MAX_SAMPLES       (MIC_SAMPLE_RATE / 1000 * MIC_RECORD_MS)  // 19200 样本
#define MIC_RING_SIZE         128        // 16ms 环形缓冲（必须为 2 的幂，供 ISR 按位与回绕），用于实时音量条
#define MIC_LIVE_FULL_SCALE   40.0f      // 实时 RMS 映射到 24 格音量条的除数（ADC 码）
#define LISTEN_EARLY_STOP_MS  300        // 录音至少 0.3 秒后，再按 A 可提前结束
#define KWS_ACCEPT_DIST       33.0f      // DTW 接受阈值（TTS 留出验证最优阈值 31.0；真机扬声器→麦克风声学路径整体抬升约 1~2，实测取 33.0 并配 margin 门限）
#define KWS_MIN_MARGIN        0.5f       // 最优词与次优词的最小距离差：差太小说明歧义/噪声大，宁可判 UNKNOWN 不乱喂

// ---------------------------------------------------------------------
// 2b. 语气（韵律）识别 —— 路线 3：听不懂字，但听得懂语气
// ---------------------------------------------------------------------
// 板子跑不动几十 MB 的离线 ASR，所以放弃「识别整句」，改用音高/语调起伏/语速/响度/停顿
// 这些韵律特征相对个人基线的偏移来判情绪（详见 prosody.h）。
// 实测背景：真人语音与内置 TTS 模板的 DTW 距离全部挤在 31~36（阈值 33），
// 判别力几乎为零，因此这里用语气给 KWS 做「辅助判定」与「歧义消解」。
#define PROSODY_ENABLE        1          // 1=启用语气识别；0=完全退回纯 KWS
#define PROSODY_RELAX_DIST    4.0f       // 语气与词极性一致时，允许超出 KWS_ACCEPT_DIST 这么多仍算命中（仅限正向词）
#define PROSODY_AMBIG_GAP     2.5f       // top1/top2 距离差小于该值视为「歧义」，用语气挑词
#define PROSODY_MIN_TONE      0.18f      // 正向语气生效门限：|语气分| 低于该值算平淡/中性
#define PROSODY_NEG_MIN_TONE  0.30f      // 负面语气生效门限（高于正向）：防止平淡/轻声说话被误判成负面
#define KWS_NEG_TTS_MAX_DIST  29.5f      // 未教学的内置 TTS 负面词，在平淡语气下必须达到此更严距离才算命中
#define KWS_NEG_TTS_MIN_MARGIN 1.5f      // 未教学的内置 TTS 负面词，在平淡语气下所需的最小次优间距
#define PROSODY_WORD_WEIGHT   0.70f      // 融合权重：词级情感分（命中词表时）
#define PROSODY_TONE_WEIGHT   0.45f      // 融合权重：语气分
#define PROSODY_STRONG_TONE   0.35f      // |语气分| 超过该值视为「语气强烈」，不参与个人基线学习（防止基线被带偏）

// ---------------------------------------------------------------------
// 2c. 菜单 / 番茄钟 / 声音采样（apps.h）
// ---------------------------------------------------------------------
// 已移除无 RTC 离线闹钟与假软时钟，专注打磨番茄钟体验；配置落在独立 8KB 擦除块
#define APPS_FLASH_ADDR       0x0007C000UL   // 应用配置独立 8KB 擦除块（宠物存档在 0x7E000，互不干扰）
#define POMO_DISTRACT_MS      10000UL         // 专注时被摇一摇打断：倒计时暂停 10 秒
#define POMO_REWARD_SCORE     0.85f           // 完成一个番茄 = 喂一句正面话（走统一情绪落地：水分/心情/成长）
#define POMO_PRESET_COUNT     4               // 番茄钟档位数：15/3、25/5、45/10、50/10（分钟）
#define POMO_CYCLE_TARGET     4               // 每 4 颗番茄为一轮，满轮自动升级为长休息
#define POMO_LONG_BREAK_MIN   15              // 长休息时长（分钟）
#define POMO_RESET_CONFIRM_MS 2200UL          // 专注超 1 分钟后，按 B 重置需在此时间窗内二次确认（防误触）
#define MENU_ITEM_COUNT       9               // 菜单项：喂养 / 番茄钟 / 摆件模式 / 声音校准 / 教它认词 / 学舌开关 / 声音开关 / 新手引导 / 家谱
#define MENU_VISIBLE_ROWS     5               // 面板一次最多显示 5 行，超出自动滚动
#define GUIDE_PAGE_COUNT      4               // 新手图文引导总页数
#define CALIB_SENTENCES       2               // 声音校准朗读句数（2 句平淡语音取均值）

// ---------------------------------------------------------------------
// 3. 初始值 / 数值上限
// ---------------------------------------------------------------------
#define INIT_WATER            70         // 首次上电水分 0..100
#define INIT_MOOD             70         // 首次上电心情 0..100
#define INIT_GROWTH           0          // 首次上电成长值
#define WATER_MAX             100
#define MOOD_MAX              100
#define GROWTH_MAX            25         // 成长值封顶（4 次升级共 20 点，再给 5 点冗余）
#define STAGE_COUNT           5          // 成长阶段数：种子/发芽/幼苗/花苞/开花
#define GROWTH_PER_LEVEL      5          // 每 5 次正面交流升一级

// ---------------------------------------------------------------------
// 4. 情绪喂养规则（正面交流 = 浇水施肥）
// ---------------------------------------------------------------------
// 情绪分阈值：score > +0.15 判正面；score < -0.15 判负面；其余中性
#define SENTIMENT_THRESHOLD   0.15f
// 正面：水分 += POS_WATER_BASE + round(POS_WATER_SCALE * score)
//       心情 += POS_MOOD_BASE  + round(POS_MOOD_SCALE  * score)
//       成长值 += POS_GROWTH（满 5 点升一级）
#define POS_WATER_BASE        8
#define POS_WATER_SCALE       6.0f
#define POS_MOOD_BASE         6
#define POS_MOOD_SCALE        8.0f
#define POS_GROWTH            1
// 负面：心情 -= NEG_MOOD_BASE + round(NEG_MOOD_SCALE * |score|)
//       不扣水分、不扣成长，但 sadHold 时间内强制低落表情
#define NEG_MOOD_BASE         8
#define NEG_MOOD_SCALE        12.0f
#define SAD_HOLD_MS           15000UL    // 负面后保持难过表情 15 秒

// ---------------------------------------------------------------------
// 5. 干旱衰减（连续 6 小时无正面交流）
// ---------------------------------------------------------------------
#define NEGLECT_GRACE_MS      (6UL * 3600UL * 1000UL)  // 6 小时宽限（21,600,000 ms）
#define DECAY_TICK_MS         60000UL                  // 宽限后每 60 秒结算一次
#define WATER_DECAY_PER_TICK  1                        // 每 tick 水分 -1（约 6 小时掉到 0）
#define MOOD_DECAY_EVERY_TICKS 2                       // 每 2 个 tick 心情 -1
#define SAVE_DECAY_EVERY_TICKS 5                       // 运行中每衰减 5 tick 自动存一次档（减少 Flash 擦写）

// ---------------------------------------------------------------------
// 6. 心情与萎蔫阈值
// ---------------------------------------------------------------------
#define MOOD_HAPPY_THRESHOLD      75     // mood >= 75 且不渴 → 开心
#define MOOD_SAD_THRESHOLD        40     // mood < 40 → 难过
#define WATER_THIRSTY_THRESHOLD   30     // water <= 30 → 口渴
// 萎蔫等级（对应精灵帧 droop_1..3）：
//   level 1: water<=30 或 mood<=40 或 sadHold
//   level 2: water<=15 或 mood<=15
//   level 3: water<=5  或 mood<=5（严重落叶）
#define DROOP1_WATER              30
#define DROOP1_MOOD               40
#define DROOP2_WATER              15
#define DROOP2_MOOD               15
#define DROOP3_WATER              5
#define DROOP3_MOOD               5

// ---------------------------------------------------------------------
// 7. 光敏昼夜 & 摇一摇（可选加分项）
// ---------------------------------------------------------------------
// 光敏原始 ADC：数值越大越亮（实测室内 ~54）；夜里低于阈值持续 2.5 秒进入睡眠
#define LIGHT_DARK_THRESHOLD      20     // <=20 视为暗
#define LIGHT_WAKE_HYSTERESIS     5      // 回差：> 阈值+5 才视为亮（实测桌面环境 28~34，8 太贴边会醒不来）
#define MODE_MIN_DWELL_MS         3000   // 昼夜模式最短停留：刚切过就先稳住，防止光敏抖动导致来回切
#define LIGHT_INVERTED            0      // 若你的板子光敏极性相反，改为 1
#define DARK_SLEEP_MS             2500UL // 持续暗 2.5 秒 → 合叶打盹
#define BRIGHT_WAKE_MS            1500UL // 持续亮 1.5 秒 → 醒来
#define SHAKE_TRIGGER_G           0.35f  // 加速度突变阈值（g），超过且连续 2 次采样判为摇动
#define SHAKE_COOLDOWN_MS         2500UL // 摇动触发冷却
#define SHAKE_MOOD_BONUS          1      // 轻摇花盆互动：心情 +1（有 10 秒冷却）
#define SHAKE_BONUS_COOLDOWN_MS   10000UL

// ---------------------------------------------------------------------
// 7b. 体感交互（倾斜 / 轻敲 / 抚摸 / 翻转 / 举高）
// ---------------------------------------------------------------------
// 板载只有 LIS3DH 三轴加速度计（没有陀螺仪），这里用重力分量做「倾斜体感」：
//   · 倾斜：重力在屏幕水平轴上的分量 gx → 植物像不倒翁一样反向倾斜并带弹簧回弹
//   · 轻敲：合加速度瞬时尖峰（先静后动、短促回落）；两次间隔 < DOUBLE_TAP_MS 判双击
//   · 抚摸：短时间内左右来回倾斜（来回 3 次）
//   · 翻转：当前重力方向与上电基准相反（点积 < FLIP_DOT）→ 整株倒立
//   · 举高：合加速度接近 0（失重）→ 植物飘起来，落地时弹一下
#define TILT_FULL_G            0.60f   // gx 达到该值（约 37°）时摆到最大幅度
// 实机确认：这颗 LIS3DH 的 X 轴 = 屏幕上下、Y 轴 = 屏幕左右（与预期差 90°），tiltX 读 Y 轴；
// TILT_AXIS_SIGN 修正左右手性（若还是反的，串口发 sim axisinv 运行时翻转，不必重新烧录）
#define TILT_AXIS_SIGN         (-1.0f)
#define TILT_SWAY_MAX_PX       7       // 植物顶端最大水平位移（逻辑像素）
#define TILT_SWAY_SIGN         (-1.0f) // 负号 = 植物保持竖直（设备右倾 → 植物向左歪）。若看着别扭改成 +1
#define TILT_PARALLAX_PX       3       // 倾斜时天空云/蝴蝶/星星的最大视差（逻辑像素）
#define SWAY_SPRING_K          42.0f   // 摆动弹簧刚度（越大越「硬」）
#define SWAY_SPRING_D          5.5f    // 摆动阻尼（越小抖得越久）
#define TAP_TRIGGER_G          0.55f   // 轻敲触发：合加速度偏离 1g 超过该值
#define TAP_RELEASE_G          0.22f   // 轻敲确认：需在该值以下回落
#define TAP_ARM_G              0.18f   // 触发前一刻必须是「静止」的（区分摇晃）
#define TAP_MIN_GAP_MS         180UL   // 两次轻敲的最小间隔
#define DOUBLE_TAP_MS          420UL   // 双击判定窗口
#define PET_MIN_TILT           0.25f   // 抚摸：倾斜幅度需超过该值才算一次来回
#define PET_FLIPS              3       // 抚摸：窗口内来回次数
#define PET_WINDOW_MS          1600UL  // 抚摸：统计窗口
#define PET_MOOD_BONUS         2       // 抚摸心情奖励
#define PET_BONUS_COOLDOWN_MS  8000UL  // 抚摸奖励冷却
#define TAP_MOOD_BONUS         1       // 双击心情奖励
#define TAP_BONUS_COOLDOWN_MS  6000UL  // 双击奖励冷却
#define FLIP_DOT               (-0.5f) // 与上电基准重力方向的点积低于该值判为倒立
#define FLIP_HOLD_MS           300UL   // 倒立需持续这么久才触发
#define UNFLIP_DOT             0.3f    // 点积回到该值以上判为翻回
#define UNFLIP_HOLD_MS         200UL
#define LIFT_MAG_G             0.40f   // 合加速度低于该值判为失重（举高/抛起）

// ---- 新增体感：画圈 / 摇篮 / 三连击 / 粒子重力 ----
#define SPIN_MIN_TILT          0.35f   // 画圈：倾斜幅度需超过该值才计入轨迹
#define SPIN_TURNS             1.0f    // 画圈：连续转满这么多圈才触发
#define SPIN_WINDOW_MS         1500UL  // 画圈：轨迹中断超过这么久就清零
#define SPIN_MS                900UL   // 画圈：整株转一圈的动画时长
#define SPIN_MOOD_BONUS        2       // 画圈心情奖励
#define SPIN_BONUS_COOLDOWN_MS 8000UL
#define ROCK_MIN_TILT          0.12f   // 摇篮：倾斜幅度（比抚摸的 0.25 小）
#define ROCK_MIN_PERIOD_MS     600UL   // 摇篮：两次换向的最小间隔（比抚摸慢）
#define ROCK_MAX_PERIOD_MS     2200UL  // 摇篮：两次换向的最大间隔
#define ROCK_FLIPS             4       // 摇篮：连续这么多次慢速来回才触发
#define ROCK_MOOD_BONUS        2       // 摇篮心情奖励
#define ROCK_BONUS_COOLDOWN_MS 15000UL
#define FX_GRAV_PX             160.0f  // 粒子重力场：倾斜 1.0 时粒子获得的侧向加速度（逻辑像素/秒²）
#define LIFT_HOLD_MS           80UL
#define LIFT_FLOAT_PX          8       // 失重时植物上浮的逻辑像素
#define DIZZY_MS               2600UL  // 眩晕表情持续
#define GIGGLE_MS              2200UL  // 咯咯笑表情持续
#define SURPRISE_MS            900UL   // 惊讶表情持续
#define SHY_MS                 2600UL  // 害羞表情持续
#define BOUNCE_V_TAP           60.0f   // 轻敲弹跳初速度（逻辑像素/秒）
#define BOUNCE_V_DTAP          85.0f   // 双击弹跳初速度
#define BOUNCE_GRAVITY         260.0f  // 弹跳重力（逻辑像素/秒²）

// ---- 角色整体倾斜 + 撞边框（像有重力一样被拽向低的一侧，冲过头就撞屏幕边框）----
// 倾斜量 tiltX 相当于「重力方向」：设备右倾 → 角色整体向右滑、向右歪；
// 滑到屏幕边缘（±BODY_SLIDE_MAX_PX）且仍在向外运动 → 反弹 + 触发撞击动画。
// 用力摇晃（合加速度峰值 > SHAKE_HARD_G）会给一个更大的速度冲量，直接把它甩到边框上。
#define BODY_TILT_DEADZONE     0.50f   // 倾斜量低于该值（约 18°）角色整体不动，只有植物摆动；超过后线性放大到满幅
#define BODY_SLIDE_MAX_PX      46      // 角色整体最大水平位移（逻辑像素）：此时贴到屏幕左右边框
#define BODY_MAX_DEG           20.0f   // 倾斜到底时角色整体倾角（度，正=顺时针）
#define BODY_SPRING_K          28.0f   // 归位弹簧刚度（越大回中越快）
#define BODY_SPRING_D          4.2f    // 归位阻尼（偏小 → 冲过头撞边框）
#define SHAKE_HARD_G           0.80f   // 「用力摇晃」阈值：合加速度偏离 1g 超过该值（且 mag>1g）
#define SHAKE_HARD_COOLDOWN_MS 1200UL  // 用力摇晃事件的冷却
#define SHAKE_BODY_IMPULSE     120.0f  // 轻摇给角色的速度冲量（逻辑像素/秒）——只会晃一下
#define SHAKE_HARD_IMPULSE     700.0f  // 用力摇晃的速度冲量——足以撞到边框（弹簧下峰值位移≈79px > 46px）
#define SHAKE_ANG_IMPULSE      90.0f   // 轻摇角速度冲量（度/秒）
#define SHAKE_HARD_ANG_IMPULSE 260.0f  // 用力摇晃角速度冲量
#define BONK_RESTITUTION       0.45f   // 撞边框后的反弹系数
#define BONK_MIN_SPEED         40.0f   // 触发撞击动画的最小撞击速度（逻辑像素/秒）
#define BONK_COOLDOWN_MS       350UL   // 连续撞击动画的最小间隔
#define BONK_STAR_COUNT        5       // 撞击时迸出的星星数

// ---------------------------------------------------------------------
// 8. 界面与动画时序
// ---------------------------------------------------------------------
#define ANIM_FRAME_MS         50         // 渲染节拍：50ms 一帧（目标 20fps，脏矩形只推变化区域）
#define BUBBLE_CHAR_MS        55         // 待机台词打字机速度：每字 55ms
#define BUBBLE_FAST_CHAR_MS   32         // 用户识别结果回显速度
#define BUBBLE_REPLY_CHAR_MS  50         // 宠物回复打字机速度
#define REACT_USER_PHASE_MS   1200UL     // 反应阶段先显示「你: xxx +0.93」多久
#define REACT_DURATION_MS     3000UL     // 情绪反应动画总时长
#define REACT_SHORT_MS        2100UL     // 中性/没听清/没学会等较短反应时长
#define UPGRADE_DURATION_MS   3600UL     // 升级动画总时长
#define UPGRADE_SWAP_MS       1000UL     // 升级时先显示用户句子多久再切到升级台词
#define IDLE_BUBBLE_MIN_MS    5500UL     // 待机气泡最小间隔
#define IDLE_BUBBLE_EXTRA_MS  3500UL     // 待机气泡随机附加间隔
#define ZZZ_SPAWN_MS          1700UL     // 睡眠时 Zzz 粒子间隔
#define LEAF_SPAWN_MS         2300UL     // 严重枯萎时落叶粒子间隔
#define LOG_PERIOD_MS         5000UL     // 调试日志周期（DEBUG_LOG=1 时）

// ---------------------------------------------------------------------
// 9. 引脚别名（沿用 Seeed variant.h 定义，集中列出便于查阅）
// ---------------------------------------------------------------------
#define PIN_KEY_A       WIO_KEY_A
#define PIN_KEY_B       WIO_KEY_B
#define PIN_KEY_C       WIO_KEY_C
#define PIN_5S_PRESS    WIO_5S_PRESS
#define PIN_5S_UP       WIO_5S_UP
#define PIN_5S_DOWN     WIO_5S_DOWN
#define PIN_5S_LEFT     WIO_5S_LEFT
#define PIN_5S_RIGHT    WIO_5S_RIGHT
#define PIN_BUZZER      WIO_BUZZER
#define PIN_MIC         WIO_MIC
#define PIN_LIGHT       WIO_LIGHT
#define PIN_SD_DET      SDCARD_DET_PIN

// ---------------------------------------------------------------------
// 10. 存储
// ---------------------------------------------------------------------
#define SD_SAVE_PATH        "/emotion_plant.json"   // 插卡时的主存档路径（JSON）
#define PERSIST_VERSION     1                        // 存档版本号
#define SD_SPI_HZ           4000000UL                // microSD SPI 时钟
// 内部 Flash 后备存档地址：SAMD51 最后 1 个 8KB 擦除块（0x7E000..0x7FFFF）的首页。
// 固件镜像远小于 0x7E000（约 300KB，镜像起点 0x4000），该块不参与链接，可作为掉电存档页；
// storage.cpp 上电时还会用链接符号 __etext 做越界保护，若未来固件长大到碰到这里会拒绝擦写。
#define FLASH_SAVE_ADDR     0x0007E000UL             // 内部 Flash 存档页地址（512B 对齐）
#define FLASH_SAVE_PAGE_SIZE 512UL                   // SAMD51 主 Flash 页大小（字节）
#define FLASH_SAVE_ROW_SIZE  8192UL                  // SAMD51 主 Flash 擦除块大小（16 页）

// ---------------------------------------------------------------------
// 11. 六个「奇思妙想」参数（心情调色板 / 语气回声 / 专注花园 / 隐藏咒语 / 生态缸 / 跨代传承）
// ---------------------------------------------------------------------
// 11.1 心情调色板：按心情给白天整屏调色板一个「颜色气质」（夜晚 1-bit 不受影响）
//     sat = 饱和度倍率（1=原始，>1 更艳，<1 褪色）；warm = 色温（正=偏暖，负=偏冷）；dim = 压暗
#define LOOK_HAPPY_SAT       1.25f
#define LOOK_HAPPY_WARM      0.55f
#define LOOK_SAD_SAT         0.50f
#define LOOK_SAD_WARM       (-0.70f)
#define LOOK_SAD_DIM         0.08f
#define LOOK_THIRSTY_SAT     0.80f
#define LOOK_THIRSTY_WARM    0.35f
#define LOOK_THIRSTY_DIM     0.06f
#define LOOK_SLEEP_SAT       0.70f
#define LOOK_SLEEP_WARM     (-0.30f)
#define LOOK_SLEEP_DIM       0.14f
#define LOOK_FOCUS_SAT       0.85f
#define LOOK_FOCUS_WARM     (-0.35f)
#define LOOK_FOCUS_DIM       0.04f
#define LOOK_ECO_SAT         0.92f    // 生态缸：略微收一点，让摆件更耐看
#define LOOK_ECO_DIM         0.06f

// 11.2 植物语学舌回话：模仿你的语调轮廓 + 语速 + 句长，用五声音阶植物语回话并同步嘴型
#define ECHO_SEGS            10       // 学舌最多音节数（按句长自适应 4..10 个）
#define ECHO_BASE_HZ         880      // 基准音高（A5，可爱精灵音色；开心偏亮、低落偏柔）
#define ECHO_NOTE_MS         70       // 中等语速基准音长（快说缩到 48ms，慢说拉到 115ms）
#define ECHO_SEMI_SCALE      1.15f    // 略微夸大语调起伏（1.15×），学舌更灵动可爱
#define ECHO_MAX_SEMI        12       // 轮廓偏移钳位（±半音）
#define ECHO_MIN_SEGS        3        // 有效段数不足就不哼（没听清轮廓）
#define MIMIC_QUESTION_SEMI  2.2f     // 尾音比句首上扬超过此半音数 → 判为疑问句语调

// 11.3 专注花园：每完成一次专注，后景草地多一朵花
#define GARDEN_MAX           32       // 花园最多保留几朵（满了替换最旧的一朵）
#define GARDEN_Y_MIN         85       // 花头落地的行范围（逻辑像素：草地上、气泡之上）
#define GARDEN_Y_MAX         91

// 11.4 生态缸待机：长期无互动时退成慢节奏摆件
#define ECO_IDLE_MS          120000UL // 多久没互动进入生态缸（2 分钟）
#define ECO_SNAIL_PERIOD_MS  45000UL  // 蜗牛多久爬过一次
#define ECO_SNAIL_SPEED_PX   6        // 蜗牛爬行速度（逻辑像素/秒）

// 11.5 跨代传承
#define LINEAGE_MAX          8        // 最多记几代祖先
#define LINEAGE_HOLD_MS      2000UL   // 家谱面板里长按 B 多久 = 移栽归档

#endif // CONFIG_H
// =====================================================================
// 界面布局（逻辑坐标 160×120，屏幕 2× 放大；与 tools/art_preview.py 的预览保持一致）
// =====================================================================
#define UI_PLANT_X        56      // 植物精灵左上角
#define UI_PLANT_Y        40
#define UI_SHADOW_Y       87      // 盆底所在行（地面阴影起点）
#define UI_HUD_L_X        2       // 左胶囊：阶段图标 + 阶段名 + LV + 进度格
#define UI_HUD_L_Y        2
#define UI_HUD_L_W        56
#define UI_HUD_H          21
#define UI_HUD_R_X        60      // 右胶囊：水分条 + 心情条
#define UI_HUD_R_W        98
#define UI_TAG_Y          25      // 第二行：心情标签 / 聆听音量条
#define UI_TAG_H          11
#define UI_METER_X        42      // 聆听音量条胶囊
#define UI_METER_W        76
#define UI_BUBBLE_X       4       // 底部对话气泡
#define UI_BUBBLE_Y       96
#define UI_BUBBLE_W       152
#define UI_BUBBLE_H       22
#define UI_MODE_ANIM_MS   600     // 昼夜切换溶解时长（毫秒）
