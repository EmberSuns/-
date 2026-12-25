# 昼夜双模式像素风 · 情绪喂养植物赛博宠物（Wio Terminal MVP）

> 对着植物说话就是在「养」它：夸奖 = 浇水施肥，恶语 = 让它难过，冷落 6 小时会慢慢枯萎，但一句好话就能救回来。
> 美术已整版重做为**昼夜双模式**：白天是 85 色多彩像素世界（蓝天 / 太阳 / 三层山丘 / 野花 / 蝴蝶 / 云），夜里自动切回**纯黑白 1-bit**（月亮 / 星星 / 山脊白线 / 白色贴纸风植物），切换过程用 Bayer 4×4 有序抖动逐像素溶解。
> 固件已在本机 Wio Terminal 上**编译通过并烧录运行**；离线 KWS、中文词典情感打分、5 阶段成长、干旱衰减、内部 Flash 掉电存档、昼夜切换均已实测。
>
> **接手 / 换 AI 继续开发，请先读 [`HANDOFF.md`](HANDOFF.md)** —— 里面有环境搭建、串口命令全表、Flash 分区、踩坑记录和待办清单。

**一句话实测结论**

| 指标 | 实测值 |
|---|---|
| Flash 占用 | `358,492 B / 507,904 B`（**70%**，`arduino-cli compile` 输出；含昼夜双模式美术 93,084 B + 266 字形字库） |
| 静态 RAM 占用 | `data 2,016 + bss 169,788 = 171,804 B / 196,608 B`（**87.4%**，`arm-none-eabi-size`）—— **余量只剩约 24 KB，加大数组前先算清楚** |
| 动画帧率 | 各模式稳定 **19.9–20.0 fps**（渲染节拍 `ANIM_FRAME_MS=50`，20 fps 即上限） |
| 重合成 / 推屏耗时 | `commit` 典型 **7.5–25 ms**（其中重合成 9–14 ms、SPI 推屏 0.5–4.6 ms）；昼夜溶解整屏重绘峰值 ≈127 ms |
| 单次识别耗时（离线 KWS） | 录音固定 **2400 ms** + 处理 **172–273 ms** → 按键到数值变化 **≈ 2.64 s**（< 3 s；KWS 代码本轮未改动，沿用 `logs/40_acceptance.log` 实测） |
| 掉电恢复 | 冷启动 `source=FLASH`，与断电前一致（注：**21:20 掉线事故后存档已被擦除**，现从种子开始，见第 13.9 节） |
| 体感交互 | 倾斜摆动 / 轻敲 / 双击 / 抚摸 / 摇晃眩晕 / 翻转倒立 / 举高失重 / **画圈 / 慢摇 / 三连击 / 粒子重力场**，**11 种手势全部验证通过**（`logs/61_acceptance_motion.log`、`logs/98_gyro2.log`、`logs/99_rock.log`、`logs/100_fxgrav.log`） |
| 验收原始日志 | `logs/61_acceptance_motion.log`、`logs/95_final_smoke.log`、`logs/97~100`（本轮体感）；复跑脚本 `tools/acceptance_test.py` |

---

## 1. 状态机与数值表

### 1.1 应用层状态机（`EmotionPlant.ino`）

```
                 ┌──────────── 光敏持续暗 2.5s ───────────┐
                 ▼                                        │
  ┌───────── 按键/摇一摇/亮 1.5s ─────────┐               │
  │                                      ▼               │
┌─┴──────┐  A键/OK/串口listen  ┌─────────────┐  录满2.4s  ┌──────────────┐
│  IDLE  │────────────────────▶│  LISTENING  │──────────▶│ RECOGNIZING  │
│ (待机) │◀────动画结束────────│ 实时音量条  │           │ 在线ASR(可选)│
└─┬──────┘  2.1~3s           └─────────────┘           │  →离线KWS    │
  │  ▲                                                   └──────┬───────┘
  │  │ 动画结束(3.0s/2.1s)                                        │
  │  └──────────────┬───────────────────┐                       │
  │                 │                   │                       ▼
  │          ┌──────┴──────┐     ┌──────┴──────┐        情感判定 score∈[-1,1]
  └──────────│ REACT 反应   │     │ APP_UPGRADE │         │ 正面/负面/中性
             │ POS/NEG/    │     │ 3.6s 升级动画│◀────────┤ growth 满 5 触发升级
             │ NEUTRAL/    │     │ enter帧+音效 │         ▼
             │ UNKNOWN/    │     └─────────────┘   数值更新+存档
             │ NOVOICE     │
             └─────────────┘
  ┌─────────────┐  暗≥2.5s / sim sleep   ┌─────────────┐
  │ APP_SLEEP   │◀───────────────────────│ 任意模式    │
  │ 打盹+Zzz气泡│───────────────────────▶│ 返回 IDLE   │
  └─────────────┘  亮≥1.5s / 按A / sim wake └─────────────┘
```

- **非阻塞**：`loop()` 全程 `millis()` 推进，无长时间 `delay()`；`LISTENING` 用 8 kHz 定时中断采样，录音满 2.4 s 或超过 2.7 s 自动结束；`REACT`/`UPGRADE` 期间按键/聆听被忽略（串口返回 `[CLI] busy mode=...`）。
- **按键**：A / 五向中键 = 聆听（录音 >0.3 s 再按可提前结束）；B = 夸奖演示（等价 `sim 你真漂亮`）；C = 责备演示（等价 `sim 你真讨厌`）；B/C 仅在 IDLE/SLEEP 生效（睡眠时先唤醒再注入），A 在 IDLE 开始聆听、SLEEP 时唤醒并聆听。
- **串口 CLI**（115200，`help` 可看全部）：`status`、`save`、`reset`、`listen`、`teach <0..15>`、`teach clear`、`dumpmic [step]`、`sim <句子>`、`sim advance <秒>`、`sim light <raw|auto>`、`sim shake`、`sim sleep`、`sim wake`、`sim mode <day|night|auto>`（强制/自动切换昼夜渲染模式）。`reboot` 命令虽保留但未在验收中使用（冷启动通过重新上传固件验证）。
- **调试日志开关**：`config.h` 的 `DEBUG_LOG`（默认 1）。所有日志经 `debugOn()`——仅当 USB 串口主机置位 DTR 才输出，避免主机不读串口时 USB CDC 阻塞主循环。

### 1.2 成长状态机（5 阶段，每级 5 点成长值）

| 阶段 | 名称 | growth 区间 | 精灵 | 进入动画 / 音效 |
|---|---|---|---|---|
| 0 | 种子 | 0–4 | `ART_SPRITES[0]`（8 帧，逻辑 48×48 = 屏幕 96×96） | 初始阶段，无升级 |
| 1 | 发芽 | 5–9 | `ART_SPRITES[1]` | `enter` 拉伸帧 + 上抛回落 + 左右摇 `UPGRADE_DURATION_MS=3600 ms`；8-bit `SND_UPGRADE` fanfare（`jingleSemis` 随阶段变调） |
| 2 | 幼苗 | 10–14 | `ART_SPRITES[2]` | 同上，更高音 |
| 3 | 花苞 | 15–19 | `ART_SPRITES[3]` | 同上 |
| 4 | 开花 | 20–25（封顶） | `ART_SPRITES[4]` | 同上，最高音 |

- 每次正面交流 `growth += 1`；`stage = min(growth / 5, 4)`；**连续 5 次正面交流必升一级**（`upgraded=1` 时进入 `APP_UPGRADE`，打印 `[UPGRADE] from= to= name= growth= jingleSemis=`）。
- 每阶段 **8 帧**（帧序）：`0 center`（直立）、`1 left`（左摇）、`2 right`（右摇）、`3 blink`（眨眼/闭眼）、`4 enter`（升级拉伸入场）、`5 droop_1`（轻度耷拉）、`6 droop_2`（重度耷拉）、`7 droop_3`（枯萎落叶）。
- 每个阶段都有**白天 8bpp RLE** 与**夜晚 2bpp**（0 透明 / 1 黑 / 2 白，轮廓外烘焙 1 px 黑色 halo）两份数据，几何完全一致，只换渲染模式。

### 1.3 心情状态与萎蔫等级

- **心情状态优先级**（`petMoodState`）：`SLEEPING`（光敏睡眠）> `SAD`（`sadHold` 15 s 内 或 `mood < 40`）> `THIRSTY`（`water <= 30`）> `HAPPY`（`mood >= 75`）> `NORMAL`。
- **萎蔫等级**（`petDroopLevel` → 选 `droop_1..3` 精灵帧，难过反应强制耷拉+颤抖+泪滴）：

| 等级 | 条件（满足任一） | 表现 |
|---|---|---|
| 0 挺拔 | 其余 | 摇曳/呼吸/眨眼循环 |
| 1 耷拉 | `water <= 30` 或 `mood <= 40` 或负面保持期内 | `droop_1`、慢下沉 1 px |
| 2 重度萎蔫 | `water <= 15` 或 `mood <= 15` | `droop_2`；进入时掉落叶粒子+求救气泡 |
| 3 严重枯萎 | `water <= 5` 或 `mood <= 5` | `droop_3`；持续落叶粒子（`LEAF_SPAWN_MS=2300 ms`），可被正面交流救活 |

### 1.4 情绪判定（中文词典法，`sentiment.cpp`）

- 词表：**66 条情感词**（正面如 真棒+1.10、漂亮/可爱/喜欢/开心/谢谢 +1.00；负面如 讨厌/闭嘴/笨蛋/坏蛋/走开 −1.00…）；**12 个否定词**（不是/没有/不要/并不/毫不/从不/不太/不/没/别/未/无）；**17 个程度副词**（非常/特别/超级/十分/极其/有点/稍微/最…，权重 0.65–2.0，可叠乘封顶 2.0）。
- 规则：最长匹配情感词 → 命中词前 **5 个汉字窗口**内若有否定词则极性反转 → 同窗口内若有程度副词则乘权重 → 累加后 `score = Σw / (1 + 0.5 × 命中数)` 并裁剪到 `[-1, +1]`。
- 判定阈值：`score > +0.15` 正面，`score < -0.15` 负面，其余中性。
- 例：`你真漂亮` = 漂亮1.0×真1.4=1.4 → `/1.5 = +0.933`；`你真不漂亮` = 漂亮被「不」反转 → −0.933；`非常漂亮` = 1.0×2.0(封顶) → `1.0`。

### 1.5 情绪喂养数值表（`config.h`，集中可调）

| 事件 | 公式 / 规则 | 实测样例（score） | 数值变化 |
|---|---|---|---|
| 正面交流（`score > 0.15`） | `water += 8 + round(6×score)`；`mood += 6 + round(8×score)`；`growth += 1`；清零 `neglectMs/decayTicks` | 你真漂亮 0.933 | water +14，mood +13，growth +1 |
| | | 非常漂亮 1.000（封顶） | water +14，mood +14，growth +1 |
| | | 可爱 0.667（声学命中） | water +12，mood +11，growth +1 |
| 负面交流（`score < −0.15`） | `mood -= 8 + round(12×|score|)`；不扣水/成长；进入 15 s `SAD_HOLD`，强制耷拉 | 你真讨厌 −0.933 | mood −19（83→64），droop 0→1 |
| | | 你真不漂亮 −0.933 | mood −19（64→45） |
| 中性（`|score| ≤ 0.15`） | 数值不变，不重置旱计时；短反应 2.1 s | 晚安 0.000 | 70→70 |
| 成长升级 | `growth` 每满 5 点升 1 阶段（最多 4 级，growth 封顶 25） | 连续 5 次你真漂亮 | growth 4→5，stage 0→1（发芽），`upgraded=1` |
| 连续无正面交流（干旱） | 宽限 `6 h`（21,600,000 ms）内不衰减；满 6 h 起每 `60 s` 一个 tick：`water −1/tick`，每 2 tick `mood −1`；每 5 tick 自动存档；`millis()` 累计运行时长 | `sim advance 21600` | ticks +1，water 100→99，mood 100 |
| | | `+1800 s` | ticks +30，water 99→69，mood 100→85 |
| | | `+3600 s` | ticks +60，water 69→9，mood 85→55，droop 0→2 |
| | | `+14400 s` | ticks +240，water 9→0，mood 55→0，droop 2→3（落叶） |
| 枯萎后救活 | 同正面规则，立刻清空旱计时；droop 随数值回升 | `你真漂亮`（0/0 时） | water 0→14，mood 0→13，growth 5→6，droop 3→2，后续继续喂可回 0 |
| 轻摇花盆 | 加速度突变 >0.35 g 连续 2 次；2.5 s 冷却；`mood +1`，10 s 奖励冷却 | `sim shake` | `forced=1 moodBonus=1`，mood 70→71 |
| 光敏昼夜 | 光敏原始值 ≤20 且持续 2.5 s → 睡眠；>28 持续 1.5 s → 唤醒（回差 8）；睡眠中冒 Zzz 粒子/气泡（干旱时钟仍按运行时间推进） | `sim light 0` / `auto` | 2.53 s 进入 `[SLEEP] enter`；1.52 s `[SLEEP] wake morning=1` |

> 其他集中参数（`config.h`）：`MIC_RECORD_MS=2400`、`MIC_MAX_SAMPLES=19200`、`KWS_ACCEPT_DIST=33.0`、`KWS_MIN_MARGIN=0.5`、`ANIM_FRAME_MS=50`、`BUBBLE_CHAR_MS=55`、`REACT_DURATION_MS=3000`、`REACT_SHORT_MS=2100`、`UPGRADE_DURATION_MS=3600`、`IDLE_BUBBLE_MIN_MS=5500`、`LOG_PERIOD_MS=5000`、`FLASH_SAVE_ADDR=0x7E000`、`SD_SAVE_PATH=/emotion_plant.json`、`ONLINE_ASR_TIMEOUT_MS=3000`。

### 1.6 持久化（`storage.cpp`）

- 优先：microSD（FAT32，`/emotion_plant.json`，JSON 文本）；无卡/挂载失败：SAMD51 内部最后 8 KB 擦除块 `0x7E000` 手写 NVMCTRL 掉电存档（`FlashStorage` 库不支持 SAMD51，故自行实现 EB 擦块 → PBC → 写页缓冲 → WP，28 字节 `PersistData`（`sizeof(PersistData)`，含 2 字节对齐填充）：magic/version/FNV 校验 + 全部字段）。
- 首次上电默认 `water=70, mood=70, growth=0`；每次喂养/升级/重置/快进/每 5 tick 自动存档。
- 运行时干旱衰减用 `millis()` 增量累计到 `neglectMs`；重启后从存档的 `neglectMs` 续算（**关机期间不计时**，仅累计开机运行时长）。

---

## 2. 界面布局示意（逻辑 160×120 → 屏幕 320×240，2× 放大）

![昼夜双模式整屏预览（离线合成，非实机照片）](assets/art/preview_sheet.jpg)

```
 逻辑坐标 x=0                                                     x=159
 y=0   ┌────────────────┐ ┌─────────────────────────────────────┐
       │ 阶段图标 16×16 │ │ 水滴 ▓▓▓▓▓▓▓▓░░  10 段进度条        │  顶栏 y=2..23
       │ 开花 LV5       │ │ 爱心 ▓▓▓▓▓▓▓▓▓░                     │  左胶囊 (2,2,56×21)
       │ ■■■■■ 阶段进度 │ └─────────────────────────────────────┘  右胶囊 (60,2,98×21)
 y=25  │ MOOD HAPPY                          OFFLINE ☀ / ☾       │  标签行 y=25..36
       │                聆听时：音量条 (42,25,76×11)             │
       │                      ┌────────────┐                     │
       │                      │ 植物 48×48 │  逻辑 (56,40)       │  主精灵（8 帧）
       │                      │ 5 阶段精灵 │                     │
       │                      └────────────┘                     │
       │                ▂▂▂ 抖动地面阴影 y=87 ▂▂▂                │
       │   ✦ 粒子：爱心 / 音符 / 星星 / 水滴 / 泪滴 / 落叶 / Zzz  │
 y=96  │   ┌───────────────────────────────────────────────────┐  │
       │   │ 你好呀 / 今天真美      气泡 (4,96,152×22)          │  │ 打字机逐字
 y=118 │   └───────────────────────────────────────────────────┘  │
 y=119 └─────────────────────────────────────────────────────────┘
```

- **双模式同一套几何**：白天用 85 色全局调色板（`ART_PAL[]`，RGB565）；夜晚把同一张画烘焙成 1-bit 背景 + 2bpp 精灵，**只输出纯黑 `0x0000` 与纯白 `0xFFFF`**，层次只用有序抖动，无灰度、无彩色、无抗锯齿。
- **昼夜切换**：`gWorldOverride`（0 自动 / 1 强制白天 / 2 强制夜晚）——自动模式跟随光敏 `sensorsLightIsDark()`；串口 `sim mode day|night|auto` 可强制。切换时 `rendererSetNight(night, animate=true)` 用 Bayer 4×4 阈值逐像素溶解（`UI_MODE_ANIM_MS=600`），上电首帧按光敏直接进入对应模式（不溶解）。
- **顶栏**：左胶囊 = 16×16 阶段图标 + 中文阶段名 + `LVn` + 5 格阶段进度；右胶囊 = 水滴 / 爱心图标 + 10 段水分条 / 心情条（空槽用稀疏点阵）。
- **标签行**：左 `MOOD HAPPY/NORMAL/SAD/THIRSTY/SLEEP`、右 `OFFLINE` + 太阳/月亮图标（图标随昼夜模式变化）。
- **主精灵**：逻辑 (56,40) 起 48×48，屏幕 2× 放大即 96×96；待机循环 = 中心 → 左摇 → 中心 → 右摇，每 5.2 s 眨眼一次；地面抖动阴影 `y=87`。
- **氛围层**：3 朵云（白天）、蝴蝶 2 帧、萤火虫 2 帧（夜晚）、星星 2 帧；植物所在竖条（x 50..112）夜里不画山脊线与点阵，保证主角轮廓干净。
- **对话气泡**：(4,96,152×22) 白底黑字，带指向植物的小尾巴；中文 16×16 按屏幕 1× 原生绘制，ASCII 5×7（1×/2×）；按 `BUBBLE_CHAR_MS=55` 打字机逐字显示，只重合成新增字符的 span。白天台词如「今天也要开心!」「陪我聊聊吧…」「按A说说话」，夜晚换成「晚安啦」「好安静」。

---

## 3. 模块划分

```
firmware/EmotionPlant/
├── EmotionPlant.ino     主程序：模式状态机、按键/CLI、气泡/反应/升级调度、粒子、setup/loop
├── config.h             集中参数表（本 README 第 1 节全部数值均在此）
├── audio_sampler.h/.cpp 音频采样：TC3 8kHz 中断直读 ADC1 AIN12；录音缓冲 19,200 样本；光敏 aux 通道切换
├── speech_recognizer.h/.cpp 离线 KWS：VAD 聚类 → MFCC(12维 CMN Q4) → USAD8+L1 DTW + 剪枝；个人模板 teach
├── online_asr.h/.cpp    可选在线 ASR 接口（默认 ENABLE_ONLINE_ASR=0，不依赖网络库，调用即返回 DISABLED）
├── sentiment.h/.cpp     中文词典情感判定：66 情感词 + 12 否定词 + 17 程度副词，输出 -1~+1
├── pet_state.h/.cpp     宠物状态机：成长/心情/萎蔫/喂养公式/6h 干旱衰减/睡眠标志
├── renderer.h/.cpp      昼夜双模式分块重合成渲染：脏矩形 → ≤128×64 屏幕块 → 背景 + 场景回调 + 一次 DMA 推屏
├── storage.h/.cpp       持久化：microSD JSON 主存档 + SAMD51 内部 Flash NVMCTRL 后备
├── sound.h/.cpp         蜂鸣器：TC0 比较中断方波 + 非阻塞音符队列（开机旋律/开心/难过/升级/点击）
├── optional_sensors.h/.cpp 光敏昼夜（与麦共用 ADC1 的 aux 采样）+ LIS3DH 摇一摇
└── generated/           自动生成资源（PROGMEM）：art_palette.h、art_bg.h、art_sprites.h、art_icons.h、art_ids.h、zh_font.h、font5x7.h、kws_templates.h
firmware/libraries/Seeed_Arduino_FS/   vendored microSD/FAT 文件系统库
```

| 模块 | 关键接口 | 说明 / 设计要点 |
|---|---|---|
| 音频采样 | `audioInit()`、`audioStartRecording()`、`audioStopRecording()`、`audioLiveRms()`、`audioReadAuxAdc()` | 避免在 8 kHz ISR 内调 `analogRead()`；ADC1 常开只触发转换。光敏 PD1 与麦克风 PC30 共用 ADC1 通道，`analogRead(PIN_LIGHT)` 会把 ADC1 切到 AIN15 并关闭导致录音读到光敏值——因此新增临界区 `audioReadAuxAdc()` 采完光敏后恢复 AIN12（真机验证 `adcInput=0x180C adcCtrla=0x402`）。 |
| 离线 KWS | `kwsInit()`、`kwsRecognize()`、`kwsTeachFromAudio()` | **分层识别理由**：① 默认本地 MFCC-DTW 固定 16 词（你好/真棒/喜欢你/谢谢/开心/漂亮/可爱/加油/讨厌/闭嘴/笨蛋/坏蛋/走开/晚安/再见/安静），128 条多声线 TTS 模板（89,808 B PROGMEM），零网络、可解释、可现场教学，保证断网闭环；② 在线 ASR 仅作为可选增强占位（`ENABLE_ONLINE_ASR=1` 才启用，3 s 超时/失败降级），当前默认关闭。 |
| 情感判定 | `sentimentAnalyze(text, out)` | 最长匹配 + 否定反转 + 程度加权 + 归一化裁剪；详见 1.4。 |
| 宠物状态机 | `petApplySentiment()`、`petAdvanceNeglect()`、`petMoodState()`、`petDroopLevel()`、`petResetAll()` | 纯数值逻辑，无硬件依赖，便于 `sim` 注入做确定性验收。 |
| 渲染 | `rendererInit()`、`rendererSetScene(fn)`、`rendererSetNight(night, animate)`、`rendererMarkDirty/MarkAllDirty`、`rendererBeginFrame()`、`rendererCommit()`、`rRectL/rDitherL/rPillL/rSprite/rAsset/rText/rTextWrapped`、`fxSpawn/fxUpdate/fxDraw`、`ambientUpdate/ambientDraw`、`rendererFps()`、`rendererLastComposeUs()/rendererLastPushUs()` | 脏矩形（逻辑坐标，≤12 个，**不合并成包围盒**，只跳过被完全包含者）→ 拆成 ≤128×64 屏幕块 → 每块「填背景 + 场景回调 + 一次 DMA 推屏」。调色板与夜晚等级启动时缓存到 RAM；颜色写入缓冲前统一 `be16()` 转大端（SAMD51 上 `pushColors` 走 SPI DMA 原始字节、忽略 `swap`）；块缓冲行距 = 当前块宽，保证整块连续。 |
| 存档 | `storageInit(stats)`、`storageSave(stats)`、`storageSourceName()` | 返回 `source=FLASH/SD/DEFAULT`；`PersistData` 28 字节带 FNV 校验；WP 成功判据 = DONE 且无 CMDERR（排除 ECCSE 粘滞位），擦写时关 AHB 缓存、同周期不回读，下次上电校验。 |
| 音效 | `soundInit()`、`soundPlay(SND_*)`、`soundUpdate(now)`、`soundStop()` | TC0（7.5 MHz）翻转 WIO_BUZZER，核心 `tone()/noTone()` 在 SAMD51 会卡死故自写；序列由 `millis()` 推进，不阻塞。 |
| 可选传感器 | `sensorsInit()`、`sensorsUpdate(now)`、`sensorsLightRaw()`、`sensorsSetLightOverride()` | 光敏阈值 20/回差 8；LIS3DH @ Wire1 0x18，100 Hz，±2 g。 |

**主循环时序**：`loop()` 每轮读 `now=millis()` → 推进干旱 `petAdvanceNeglect(dt)`（每 5 tick 存一次）→ 按键/摇一摇 → 模式状态机 → 串口 CLI → 周期日志（5 s）→ 传感器 100 ms 节拍（光敏睡眠/唤醒判定、摇动）→ 渲染节拍 `ANIM_FRAME_MS=50`（`appRender` + `rendererCommit`）→ `soundUpdate`/粒子更新；音频采样在 TC3 ISR 独立运行。

**串口调试日志**（可开关 `DEBUG_LOG`，`Serial.dtr()` 门禁）：`[STATUS:BOOT/CMD/PERIODIC/RESET/...] mode= stage= growth= water= mood= moodState= droop= sleeping= neglectMs= decayTicks= pos= neg= sdDet= sdReady= src= kwsTpl= userTpl= light= fps= commitUs= composeUs= pushUs=`；`[MODE] night= override=`；`[SENT] text= score= hits= ...`；`[FEED] result= score= water=old->new(d) mood=... growth=... stage=... upgraded= droop=...`；`[KWS] status= recMs= inFrames= active= noise= gate= mfcc_ms= dtw_ms= total_ms= ...`；`[REACT] start/end kind= fps= lastCommitUs= maxCommitUs=`；`[UPGRADE] from= to= name= growth= jingleSemis=`；`[SAVE] tag= flash= sd= stage= growth= water= mood= ticks=`。`[MIC]` 诊断行与 `dumpmic` 命令为保留的现场调试辅助（仅调试用，不影响正常流程）。

---

## 4. 完整可编译代码

完整工程源码位于本仓库 `firmware/EmotionPlant/`（另打包在 `dist/Wio_EmotionPlant_MVP.zip` 中，可直接解压编译），所有关键步骤均带中文注释。本次烧录固件编译结果：

```
Sketch uses 288208 bytes (56%) of program storage space. Maximum is 507904 bytes.
ELF size: text 288216, data 1792, bss 113944
```

**核心代码路径速览**（节选，完整实现见对应文件）：

1. **喂养公式**（`pet_state.cpp: petApplySentiment`）：

```cpp
if (score > SENTIMENT_THRESHOLD) {              // 正面：浇水施肥
  o.judgment = 1;
  o.waterDelta = (int8_t)(POS_WATER_BASE + (int)lroundf(POS_WATER_SCALE * score)); // 8+round(6*score)
  o.moodDelta  = (int8_t)(POS_MOOD_BASE  + (int)lroundf(POS_MOOD_SCALE  * score)); // 6+round(8*score)
  o.growthDelta = POS_GROWTH;                                                      // +1，满 5 升级
  gStats.neglectMs = 0; gStats.decayTicks = 0;                                     // 正面交流重置旱计时
  ...
} else if (score < -SENTIMENT_THRESHOLD) {      // 负面：掉心情 + 15s 低落保持
  o.moodDelta = (int8_t)(-(NEG_MOOD_BASE + (int)lroundf(NEG_MOOD_SCALE * fabsf(score)))); // -(8+round(12*|score|))
  gSadHoldUntilMs = now + SAD_HOLD_MS;
}
```

2. **离线 KWS 提速核心**（`speech_recognizer.cpp: dtwDistance`，Cortex-M4 DSP `USAD8` 一次算 4 维 L1 + 行最小值剪枝）：

```cpp
static inline uint32_t usad8(uint32_t a, uint32_t b) {   // 一次 4 对无符号字节绝对差之和
  uint32_t r;
  __asm__("usad8 %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
  return r;
}
// 帧 12 字节按 int8 存储，XOR 0x80 转无符号保序；每帧 3 条 USAD8 完成 12 维 L1：
int32_t cost = usad8(a0, load4Signed(bj + 0)) + usad8(a1, load4Signed(bj + 4)) + usad8(a2, load4Signed(bj + 8));
...
if (rowMin > limit) return 99.0f;   // 累计代价已不可能低于阈值 → 剪枝提前退出
```

VAD 改为“活跃小帧按 ≤150 ms 间隔聚类，取 RMS² 能量和最大的聚类”后再裁剪并限 120 帧（1.2 s）；旧实现取首尾活跃跨度，噪声毛刺会把 0.5 s 的词拉到 2.3 s（DTW 157–232 帧耗时 2.0–3.0 s）。优化后真机 38–62 帧，DTW 126–201 ms，识别总处理耗时 172–273 ms。

3. **NVMCTRL 内部 Flash 存档**（`storage.cpp`）：`nvmExec()` 轮询 `INTFLAG` 到 `DONE` 或 `CMDERR`（`NVM_FLAG_CMDERR=0x006E` 排除 ECCSE bit4 粘滞位），擦写期间 `NVMCTRL->CTRLA` 关 `CACHEDIS0/1`、`WMODE=MAN`；WP 成功后不在同一上电周期回读，校验由下次上电 `storageInit → unpackStats`（magic + FNV + 范围）完成。

4. **非阻塞主循环**（`EmotionPlant.ino: loop`）：`handleSerial(now)` 读取 CLI → 干旱推进 → 按键/摇动 → `switch(gMode)`（LISTENING 检查样本数/超时，REACT/UPGRADE 到期切回 IDLE，SLEEP 由光敏/按键唤醒）→ 100 ms 传感器节拍 → 50 ms 渲染节拍。所有动画由 `now - gModeStartMs` 推导，无阻塞等待。

5. **蜂鸣器 8-bit 音效**（`sound.cpp`）：TC0 比较中断翻转引脚输出方波，`soundPlay()` 只装入音符表，`soundUpdate(now)` 按 `millis()` 切下一音符；开机播 `SND_BOOT` 小旋律；开心上行琶音、难过下行小调、升级 6 音 fanfare（按阶段变调）。

6. **主入口文件**：`EmotionPlant/EmotionPlant.ino`（约 1,200 行，setup/loop + 全部交互调度）。

> 构建说明：Seeeduino:samd 核心的 `TFT_eSPI` 由 `Seeed_Arduino_LCD` 提供；`Seeed_Arduino_FS` 已随工程放在 `firmware/libraries/`，所以编译命令只需指定 `--libraries firmware/libraries`。`build/` 为构建产物目录（含 `tts_cache/` KWS 模板源 WAV 缓存，可保留复现模板）。

---

## 5. 美术 / 字模脚本

### 5.1 美术生成：程序化像素美术 → PROGMEM 头文件（`tools/art_world.py`）

- **产出**（全部 `PROGMEM`）：`generated/art_palette.h`（85 色 RGB565 调色板 + 每色夜晚等级 `ART_NIGHT_LEVEL[]`：0 黑 / 1 25% / 2 50% / 3 75% / 4 白）、`art_bg.h`（白天背景 8bpp `19,200 B` + 夜晚背景 1bpp `2,400 B`）、`art_sprites.h`（5 阶段 × 8 帧，白天 RLE `24,326 B` + 夜晚 2bpp `23,040 B`）、`art_icons.h`（阶段图标 / 8 种粒子 / HUD 图标 / 云 / 蝴蝶 / 萤火虫 / 星星共 26 个小资源）、`art_ids.h`（资源下标枚举）。**Flash 美术合计 ≈ 68,966 B**。
- **双模式烘焙**：同一份几何先画白天 8bpp，再按夜晚等级烘焙成 1-bit / 2bpp；夜晚精灵在轮廓外多烘焙 1 px 黑色 halo，保证白盆白花在黑底上轮廓干净。
- **可调点**：`PAL_DEF`（调色板与夜晚等级）、`draw_plant/draw_pot/draw_face`（植物、花盆、表情）、`make_bg_day/make_bg_night`（天空色带、山丘、星星）、`SUN_X, SUN_Y`（太阳/月亮位置）。
- **命令**：

```bash
.venv/bin/python tools/art_world.py      # 生成 generated/art_*.h + assets/art/ 联系表
.venv/bin/python tools/art_preview.py    # 按固件布局合成 320×240 整屏 mockup（昼夜/过渡/聆听/各阶段）
.venv/bin/python tools/make_preview_sheet.py   # 拼成交付用 assets/art/preview_sheet.jpg
```

- **替换动画帧**：改 `art_world.py` 里对应阶段的绘制参数后重跑上面三条命令，再重新编译烧录即可；渲染器按 `art_ids.h` 的下标取帧，不需要改渲染代码。

### 5.2 中文点阵字模子集 + ASCII 像素字体（`tools/gen_fonts.py`，本轮未改动）

- **字符集**：`tools/zh_charset.txt`（103 行短语，去重后 **158 个汉字/符号**，仅覆盖宠物台词、词典命中词、串口提示所需的屏幕用字）。
- **生成方式**：从 GNU Unifont 16.0.04 `.hex` 提取这些码点的 16×16 点阵（每字 32 B，按 Unicode 码点排序存 `ZH_FONT[158]`，带码点索引 `uint16_t`，`PROGMEM`）→ `generated/zh_font.h`；ASCII 0x20–0x7E 取自 `tools/vendor/glcdfont.c`（Adafruit GFX 经典 5×7 列点阵，可 1×/2× 放大）→ `generated/font5x7.h`。渲染时 `drawZhGlyph(cp, ...)` **二分查码点**画 16×16；缺字时画 `?` 兜底。
- **本轮限制**：本机无网络、也没有 Unifont 源文件，**字库无法重新生成**；新增台词只能在现有 158 字内选字（当前可用字含 今天晚安早好美呀啦静开花长大种子发芽幼苗花苞 等）。若要扩字，需自备 `unifont-16.0.04.hex` 后重跑：

```bash
python tools/gen_fonts.py --unifont /path/to/unifont-16.0.04.hex
```

### 5.3 KWS 模板、验收与串口脚本

- `tools/make_kws_templates.py`：用 macOS `say` 合成 16 词 × 8 声线/语速的 8 kHz WAV（缓存于 `build/tts_cache/`），按与固件逐公式一致的 VAD/MFCC/DTW 流程生成 128 条 Q4 int8 模板 `generated/kws_templates.h`（89,808 B PROGMEM），并在 `docs/kws_validation.md` 输出留出声线 112/112 命中、词外 16/16 拒识报告。
- `tools/acceptance_test.py`：真机验收自动化脚本（上传固件制造冷启动、注入用例、汇总日志）。本轮声学闭环因 `build/tts_cache/` 缺少 TTS WAV 自动跳过并如实记录。
- `tools/serial_capture.py`：串口抓取辅助。

### 5.4 旧美术（已归档，不再被固件引用）

- 旧 1-bit 精灵与图标（`assets/sprites/`、`generated/sprite_stage0..4.h`、`generated/sprite_icons.h`、`assets/preview/sprites_contact_sheet.png`、`tools/sprite_conv.py`）已移到 `legacy/art_v1/`，仅作历史参考。

---

## 6. 依赖库与烧录说明

### 6.1 环境与依赖

| 项目 | 版本 / 位置 |
|---|---|
| Arduino CLI | 1.5.1（macOS，Homebrew） |
| 开发板核心 | `Seeeduino:samd` **1.8.6**（Wio Terminal 板型 `Seeeduino:samd:seeed_wio_terminal`；自带 `Seeed_Arduino_LCD` 提供的 `TFT_eSPI`、`SPI`、`Wire`、`SD/Seeed_SD.h` 等） |
| 文件系统库 | `Seeed_Arduino_FS` 已 vendored 到 `firmware/libraries/Seeed_Arduino_FS` |
| 编译器 | `arm-none-eabi-gcc 7-2017q4`（随 Seeeduino:samd 核心安装） |
| Python 工具 | Python 3.14（项目 `.venv`），`pillow`（精灵脚本）、`pyserial`（验收/串口脚本）、`numpy`（TTS/KWS 模板），`afplay`（macOS 声学回放） |
| 联网库 | **不依赖**（`ENABLE_ONLINE_ASR=0`，无 rpcWiFi/HTTPClient 链接） |

全新机器首次配置：

```bash
arduino-cli config add board_manager.additional_urls https://files.seeedstudio.com/arduino/package_seeeduino_boards_index.json
arduino-cli core update-index
arduino-cli core install Seeeduino:samd
```

### 6.2 编译 / 烧录命令（项目根目录执行）

```bash
# 编译（约 322,144 B / 63% Flash；静态 RAM 138,032 B / 70.2%）
arduino-cli compile --fqbn Seeeduino:samd:seeed_wio_terminal \
    --libraries firmware/libraries --build-path build firmware/EmotionPlant

# 烧录（Wio Terminal USB 应用口，macOS 为 /dev/cu.usbmodem212101，Windows 为 COMx）
arduino-cli upload -p /dev/cu.usbmodem212101 --fqbn Seeeduino:samd:seeed_wio_terminal \
    --build-path build
```

- **复位/冷启动**：上传后固件自动重启；内部 Flash 存档位于 `0x7E000`（固件镜像末端约 `0x41C00`，不重叠）。如需完整擦除存档可擦除该块或用串口 `reset`（仅复位数值，不擦存档块）。
- **串口监视**：115200 8N1；用 Arduino IDE 串口监视器或 `tools/serial_capture.py`。日志默认仅在主机打开串口（DTR 置位）时打印，避免主机不读串口时卡住主循环。
- **microSD**：格式化为 FAT32 并插入卡槽后自动优先读写 `/emotion_plant.json`；本机验收时未插卡（`sdDet=0 sdReady=0`），走内部 Flash 后备。
- **现场教学**：串口发 `teach 1` 后 0.2 s 内说出「真棒」，成功返回 `[TEACH] status=OK word=1 text=真棒 frames=46`，之后识别会额外比对个人模板（仅存 RAM，重启后清空需重教）。联调中曾成功 1 次；同日复测 1 次返回 `[TEACH] status=TOO_SHORT frames=0`（`logs/41_teach_check.log`），声学稳定性同样受音量/距离影响。

### 6.3 验收实测（逐条对照，原始日志 `logs/52_acceptance_art.log` / `logs/53_final_smoke.log`）

| # | 验收标准 | 结果 | 实测证据（日志原文摘录） |
|---|---|---|---|
| 1 | 对植物说一句正面的话，3 秒内水分/心情上升 + 开心动画 + 音效 | **通过（文本注入路径；声学路径本轮未复测）** | `sim 你真漂亮` → `[SENT] text="你真漂亮" score=0.933 hits=1` → `[FEED] reason=sentence result=POSITIVE water=70->84(14) mood=70->83(13) growth=0->1` → `[REACT] start kind=POS dur=3000 user="你: 你真漂亮 +0.93" pet="最喜欢你了!"` → `[REACT] end kind=POS fps=20.0 lastCommitUs=16557`。按 A 录音 2.4 s + 识别 0.17 s ≈ 2.64 s < 3 s（上一轮声学实测）。 |
| 2 | 说一句负面的话，心情下降 + 难过动画 | **通过** | `sim 你真讨厌` → `[SENT] score=-0.933` → `[FEED] NEGATIVE water=84->84(0) mood=83->64(-19) growth=1->1 droop=0->1` → `[REACT] start kind=NEG dur=3000 pet="别这样对我…"` → `[REACT] end kind=NEG fps=20.0`。 |
| 3 | 连续 5 次正面交流升一级，有升级动画与音效 | **通过** | 复位后连续 5 次 `sim 你真漂亮`：growth 1→2→3→4→5，前 4 次 `upgraded=0`；第 5 次 `[FEED] ... growth=4->5 stage=0->1 upgraded=1` + `[UPGRADE] from=0 to=1 name=发芽 growth=5 jingleSemis=0`（3.6 s 升级动画 + `SND_UPGRADE` 变调 fanfare）。 |
| 4 | 拔电重启后成长阶段、水分、心情完全恢复 | **通过（用重新上传固件触发冷启动替代物理拔电）** | 升级后 `[SAVE] tag=CMD flash=1 sd=0 stage=1 growth=5 water=100 mood=100 ticks=0`；冷启动 `[STORAGE] det=0 sd=0 flashOk=1 source=FLASH stage=1 water=100 mood=100 growth=5` + `[STATUS:BOOT] stage=1(发芽) growth=5 water=100 mood=100 moodState=HAPPY ... src=FLASH`，与断电前完全一致。 |
| 5 | 断开 Wi-Fi 仍可完成「说话 → 识别 → 喂养」闭环 | **通过** | `[BOOT] kwsTemplates=128 words=16 onlineAsr=0 accel=1`；固件零网络库、零 Wi-Fi 初始化，`listen`/`sim` 全程走离线 KWS → 情感 → 喂养 → 动画。在线 ASR 仅为 `ENABLE_ONLINE_ASR=0` 的占位接口。 |
| 6 | 实测并报告 Flash/RAM 占用、动画帧率、单次识别耗时 | **通过** | Flash `288,208 B`（56%）；静态 RAM `115,736 B`（58.9%，剩约 80 KB 给栈/堆/块缓冲）；帧率各模式 **19.9–20.0 fps**；`commit` 典型 7.5–25 ms（重合成 9–14 ms + 推屏 0.5–4.6 ms），整屏溶解峰值 ≈127 ms；识别：录音 2400 ms + 处理 172–273 ms（KWS 代码本轮未改动，沿用上一轮实测）。 |
| 附 | 6 小时无正面交流干旱衰减、萎蔫落叶、正面救活 | **通过** | `sim advance 21600` → ticks+1 water 100→99；`+1800` → water 99→69 mood 100→85；`+3600` → water 69→9 mood 85→55 droop 0→2；`+14400` → water 9→0 mood 55→0 droop 2→3；随后 `sim 你真漂亮` → water 0→14 mood 0→13 growth 5→6 droop 3→2，`[SAVE] tag=FEED ... ticks=0`。 |
| 附 | 光敏昼夜打盹 / Zzz 气泡 | **通过（日志路径）** | `sim light 0` → 2524 ms 后 `[SLEEP] enter (dark -> doze)`，`[STATUS:CMD] mode=SLEEP ... sleeping=1 light=0`；`sim light auto` → 1520 ms 后 `[SLEEP] wake morning=1`。 |
| 附 | 加速度计轻摇花盆 | **通过（强制注入路径）** | `sim shake` → `[SHAKE] forced=1 moodBonus=1`，`[STATUS:SHAKE] mood=70→71`；LIS3DH 初始化 `accel=1`，物理摇晃未实测。 |
| 附 | 昼夜双模式切换（本轮新增） | **通过** | `sim mode night` → `[MODE] night=1 override=2`；`sim mode day` → `[MODE] night=0 override=1`；`override=0` 时跟随光敏。切换帧整屏 Bayer 溶解，`maxCommitUs≈127 ms`。 |
| 附 | 体感交互 7 种手势（本轮新增） | **通过（sim 注入路径；真实手感需实机确认）** | `sim tap` → `[TAP] double=0`；`sim dtap` → `[TAP] double=1 mood=72`（心情 +1）；`sim pet` → `[PET] forced=1 moodBonus=1 mood=74`（+2）；`sim flip/unflip` → `[FLIP] flipped=1/0`；`sim lift` → `[LIFT] weightless`；`sim land` → `[LIFT] landed`（loop 自动检测失重结束）；`sim shake` → 眩晕表情 + 落叶/花瓣。设备静置 25 s 无误触发；`[ACCEL] raw=(-36,92,-1002) mag=1.01 tiltX=-0.04`。 |
| 附 | 美术 / 字模脚本 | **通过** | `tools/art_world.py` 生成 93,084 B 昼夜美术资源（12 帧 × 5 阶段 + 27 个小资源）并编入固件；`zh_font.h` 的 158 字覆盖全部屏幕文字（预览脚本会校验「字库覆盖全部预览文字」）。 |

### 6.4 实测限制与如实说明

1. **声学识别本轮未复测**：`build/tts_cache/` 里没有 TTS WAV（模板生成缓存已清理），验收脚本自动跳过声学闭环并记录。上一轮结论仍有效但需注意：Mac mini 扬声器回放 + 板载麦克风拾音（非真人近距离）下，3 次尝试命中 1 次（播放「真棒」被识别为另一个正面词「可爱」，`dist=32.19 margin=3.52 total_ms=172.25`），词准确率不足；真人使用建议 `teach <词号>` 现场教学，或启用在线 ASR 增强。调参记录见 `docs/kws_validation.md`。
2. **屏幕观感未实拍**：Wio Terminal 的 LCD 在 `User_Setup.h` 里没有定义 `TFT_MISO`，**无法回读帧缓冲截图**，昼夜真机观感只能由 `tools/art_preview.py` 的离线合成预览 + 串口日志佐证。**RGB565 字节序**已通过代码路径确认：Arduino SAMD 的 `SPIClass::transfer16` 默认 `MSB_FIRST`（先发高字节），而 SAMD51 上 `TFT_eSPI::pushColors(uint16_t*, len, swap)` 的 DMA 分支忽略 `swap`，因此渲染器在写缓冲前统一 `be16()` 转大端并以 `pushColors(buf, len, false)` 推送。
3. **中文字库锁死 158 字**：本机无网络、无 Unifont 源，无法重新生成点阵；新增台词只能在这 158 字内选字（否则显示 `?`）。
4. **存储**：本机未插 microSD，SD 的 JSON 读写路径未真机验证；实际掉电恢复走 SAMD51 内部 Flash 后备（已验证）。插入 FAT32 卡后会自动优先使用 SD，建议自行复测一次 `sd=1`。
5. **冷启动方式**：未物理拔插电源，也未使用 `reboot`/复位指令；用重新 `arduino-cli upload` 触发芯片冷启动验证恢复。
6. **在线 ASR**：`online_asr.cpp` 仅为编译开关关闭的占位实现（返回 `ONLINE_ASR_DISABLED`），没有真实 HTTP 请求，也没有实测 3 秒超时降级；默认交付为纯离线版本。
7. **唤醒词**：未做常驻语音唤醒，通过 A 键 / 五向中键 / 串口 `listen` 触发聆听。
8. **关机时间不计入干旱**：`neglectMs` 为运行时累计（掉电重启从存档值续算），未按 RTC 墙钟补算关机期间流逝时间。

### 6.5 修复记录（美术重做后追加）

1. **屏幕不出画面（已修复）**：重写渲染器时漏了 `tft.startWrite()/endWrite()`。TFT_eSPI 的 `setAddrWindow()` 内部是 `com_begin()+com_end()`，没有外层事务时 `com_end()` 会把 CS 拉高；而 `pushColors()` 自身的 `com_begin/com_end` 是注释掉的、假定事务已开启——于是像素数据在 CS 高电平下发出，屏幕只剩初始化时的黑屏（背光由 `tft.begin()` 的 `TFT_BL` 正常点亮）。修复后每块推屏包在 `startWrite()/endWrite()` 内，实测帧率仍为 19.9–20.0 fps、`commit` 5.6–12.3 ms。
2. **推屏错位（已修复）**：块缓冲按 `TILE_W=128` 跨行存放却整块推送，宽度 < 128 的块会推出错位数据；改为行距 = 当前块宽。
3. **光敏唤醒贴边（已修复）**：`LIGHT_WAKE_HYSTERESIS` 原为 8（需 >28 才算亮），而桌面环境实测光敏值 28~34，唤醒条件贴着边，验收时出现「变暗能睡、变亮醒不来」（最后被摇一摇顺带唤醒）。改为 **5**（需 >25），实测 `sim light 0` → 2.5 s 入睡，`sim light auto` → **1.5 s 后 `[SLEEP] wake morning=1`**（`logs/62_light_wake.log`）。
4. **颜色发绿/发错（已修复）**：SAMD51 上 `pushColors(uint16_t*, len, swap)` 的两个分支都走 `_com.transfer(...)` 原始字节、忽略 `swap`；Arduino SAMD 的 `SPIClass::transfer16` 默认 `MSB_FIRST`（先发高字节），因此写缓冲前必须转成大端。修复过程中曾出现**二次交换**（RAM 调色板缓存里已经转过大端，写缓冲处又 `be16()` 一次，等于没转），表现为整屏颜色错乱（蓝天变绿）。现改为：RAM 缓存存**原始 RGB565**，字节序只在写缓冲的三个位置（`putS` / `putL` / `fillBackground`）统一交换一次。


---

## 7. 体感交互（本轮新增：倾斜 / 轻敲 / 抚摸 / 翻转 / 举高）

> **如实说明**：Wio Terminal 板载的是 **LIS3DH 三轴加速度计，没有陀螺仪**。因此这里说的「陀螺仪交互」全部按**加速度计体感**实现：倾斜取重力在屏幕水平轴的分量，敲击/摇晃取合加速度突变，翻转取重力方向与上电基准的点积，举高取失重（合加速度≈0）。所有判定都是软件实现（未使用芯片 click 中断），便于离线复现与调参。

### 7.1 七种手势与反馈

| 手势 | 判定方式 | 反馈（表情 / 动画 / 音效 / 数值） |
|---|---|---|
| **倾斜摆动** | `tiltX = gx / TILT_FULL_G(0.6g≈37°)`，驱动**弹簧阻尼**（K=42、D=5.5） | 植物像不倒翁一样**反向倾斜**并回弹抖动（盆不动、只剪切盆沿以上的行，最大 ±7 逻辑像素）；云/蝴蝶/星星/萤火虫同步**视差平移**（±3） |
| **轻敲** | 合加速度「先静（<0.18g）后尖（>0.55g）、160 ms 内回落（<0.22g）」 | 弹跳（初速 60 px/s，落地按 38% 反弹）+ **惊讶**表情 0.9 s + `SND_TAP`「叮」+ 火花 + 台词「别闹我呀 / 我在这儿呢 / 呀!」 |
| **双击** | 第二次轻敲落在 `DOUBLE_TAP_MS=420 ms` 内 | 更高弹跳 + **咯咯笑**表情 2.2 s + `SND_BOING` + 爱心/星星 + 心情 **+1**（6 s 冷却） |
| **抚摸** | `PET_WINDOW_MS=1600 ms` 内倾斜方向来回 **3 次**（幅度 >0.25） | **害羞**表情 2.6 s + 爱心×5 + **花瓣**（有花阶段）或叶子 + `SND_PURR` 呼噜音 + 心情 **+2**（8 s 冷却） |
| **摇晃** | 合加速度连续 2 拍 >0.35g（原逻辑升级） | **眩晕**表情 2.6 s（空心环眼 + 波浪嘴 + 汗滴）+ 落叶/花瓣 + `SND_DIZZY`（两个音来回晃）+ 心情 +1（10 s 冷却） |
| **翻转倒立** | 重力方向与上电基准点积 < **-0.5** 持续 300 ms | 整株精灵 **180° 旋转绘制**（花盆朝上、植物倒挂）+ 惊讶 + `SND_FLIP` 下行音 + 台词「好酷! / 啊!」；翻回时弹跳 + 咯咯笑 + `SND_BOING` |
| **举高 / 失重** | 合加速度 < **0.4g** 持续 80 ms | 植物**上浮 8 px**（阴影同步收窄）+ 惊讶 + `SND_WHOA` 上行音 + 台词「我漂了! / 太酷了!」；落地时弹跳 + `SND_BOING` |

### 7.2 美术新增（`tools/art_world.py`）

- 主精灵帧序扩到 **12 帧**：`0 center / 1 left / 2 right / 3 blink / 4 enter / 5-7 droop1-3 / 8 dizzy / 9 giggle / 10 surprise / 11 shy`，5 个成长阶段各 12 帧（白天 RLE 36,924 B + 夜晚 2bpp 34,560 B）。
- 新增 `FX_PETAL` 花瓣粒子（27 个小资源）。
- 表情在 5 个阶段、昼夜两套下均已目视确认（`assets/art/sprites_day.png` / `sprites_night.png`）。

### 7.3 渲染器能力（`renderer.cpp`）

- `rSprite(stage, frame, lx, ly, shear, rot180)`：逐行剪切（`SPRITE_SHEAR_ROW=27`，盆沿以上线性横移，盆身不动）+ 180° 旋转；脏矩形按 `|shear|+2` 外扩。
- `ambientSetParallax(px)`：云/蝴蝶/星星（减半）/萤火虫整体平移，用 `markMove()` 只重合成移动的图元。
- `FX_ASSET[]` 扩到 9 项。

### 7.4 调试与验收命令（串口 115200）

```
accel                    打印原始三轴 + mag/tiltX/tiltY/flipped/weightless
sim tilt <-1..1|auto>    强制倾斜量（验证摆动方向/幅度），auto 恢复真实读数
sim tiltinv              反转摆动方向（若实机看着「往反方向歪」时用）
sim tap / sim dtap       轻敲 / 双击
sim pet                  抚摸
sim shake                摇晃（眩晕）
sim flip / sim unflip / sim flipauto   强制倒立 / 翻回 / 恢复自动
sim lift / sim land      强制失重飘起 / 落地（落地由 loop 检测失重结束触发）
```

### 7.5 实测与待确认

- **已验证（sim 注入 + 串口日志）**：7 种手势的反应链路全部命中（`logs/61_acceptance_motion.log` 第 07b 节）；设备静置 25 s 无误触发；帧率仍为 **19.9–20.0 fps**，`commit` 8–39 ms。
- **待实机确认**：① 倾斜方向的手性（`TILT_SWAY_SIGN=-1` 按「植物保持竖直」推导，若看着别扭发 `sim tiltinv` 即可）；② 轻敲/抚摸/举高的阈值手感（`config.h` 7b 节集中可调）；③ 屏幕观感（LCD 无 `TFT_MISO`，无法回读截图，见 `assets/art/motion_day.jpg` / `motion_night.jpg` 离线合成预览）。
- **体感仅在待机/睡眠生效**：聆听、识别、升级动画期间不响应，避免打断核心闭环；睡眠时轻敲/抚摸会把它叫醒。

## 8. 角色整体倾斜 + 撞边框（最新一轮：像有重力一样滑过去、撞到边框）

> 上一轮只有「盆沿以上的植物」做剪切摆动，花盆本身不动。这一轮把**整个角色（花盆 + 植物）**都交给物理：倾斜量当作重力方向，角色整体滑向低的一侧并歪过去，冲过头就**撞上屏幕左右边框**，反弹并触发撞击动画。

### 8.1 物理模型（`physicsUpdate` 第 4 段）

| 环节 | 做法 | 参数（`config.h`） |
|---|---|---|
| **轴向修正** | 实机确认：LIS3DH 的 **X 轴 = 屏幕上下、Y 轴 = 屏幕左右**（与预期差 90°）。`tiltX` 改为读 **Y 轴**，`tiltY` 读 X 轴；「抚摸」判定同步改用 Y 轴 | — |
| 手性修正 | 左右手性由 `TILT_AXIS_SIGN` 决定（运行时 `sim axisinv` 可翻） | `TILT_AXIS_SIGN -1.0` |
| 触发死区 | `|tilt| < BODY_TILT_DEADZONE`（约 18°）时角色整体**不动**，只有植物摆动；超过后线性放大到满幅 | `BODY_TILT_DEADZONE 0.50` |
| 重力方向 | `bodyTarget = bt × (BODY_SLIDE_MAX_PX - 4)`（`bt` = 过完死区的倾斜量），倾斜到底时贴在边框内侧 4px | `BODY_SLIDE_MAX_PX 46` |
| 整体位移 | 欠阻尼弹簧 `a = K(target - x) - D·v` | `BODY_SPRING_K 28.0`、`BODY_SPRING_D 4.2` |
| 整体倾角 | 同一组弹簧驱动 `degTarget = tilt × BODY_MAX_DEG`（绕**盆底中心**旋转，正 = 顺时针） | `BODY_MAX_DEG 20.0` |
| 撞边框 | `|x| ≥ 46` 且仍在向外运动 → `appBonk()`：速度按恢复系数反弹、顶部反向回弹 | `BONK_RESTITUTION 0.45`、`BONK_MIN_SPEED 40`、`BONK_COOLDOWN_MS 350` |
| 用力摇晃 | `mag > 1.0g` 且突变 `> 0.8g`（独立 1.2 s 冷却）→ 直接给 700 px/s 速度 + 260°/s 角速度冲量，方向取当前倾斜符号（平放时随机） | `SHAKE_HARD_G 0.80`、`SHAKE_HARD_IMPULSE 700`、`SHAKE_HARD_ANG_IMPULSE 260` |
| 轻摇 | 只给 120 px/s 小冲量，晃一下但撞不到边框 | `SHAKE_BODY_IMPULSE 120`、`SHAKE_ANG_IMPULSE 90` |

**为什么留 4px 余量**：倾斜到底时角色「贴」在边框内侧，只有冲过头的那一下才撞——持续倾斜不会无休止地连环撞；`BONK_MIN_SPEED 40` 再兜一层，慢速贴边不算撞。

### 8.2 撞击反馈（`appBonk`）

- 物理：**一定**反弹（`vx = -vx × 0.45`）+ 顶部反向角速度冲量；动画与音效只在「够快（≥40 px/s）+ 距上次 ≥350 ms」时播放。
- 画面：**星星 ×5** 打在左/右边框（屏幕 x = 4 / 316）、**惊讶**表情、`SND_BONK` 撞击音、台词「别闹啦 / 呀! / 头都大了」。
- 只在待机/睡眠播放；睡眠时会把宠物叫醒。聆听/识别/升级动画期间不打断。

### 8.3 渲染（`rSpriteRot`，`renderer.cpp`）

- **逆向映射**：目标像素反算源像素（绕盆底中心 (24,47) 旋转），纯硬边、**无抗锯齿**，与全片像素风一致；剪切仍在源空间施加（先剪切再整体旋转）。
- **地面接触**：绕盆底中心旋转时较低的那个角会陷进地面 `14·|sin(deg)|`，整体抬起同样高度 → 花盆是「用一只角撑着地」而不是穿进土里；阴影随整体位移平移。
- **夜晚 1-bit 不回退**：旋转时不再采样预烘焙的 2bpp 精灵（最近邻会把抖动图案打碎成噪点），改为按「白天调色板索引 + 屏幕坐标对齐的抖动」现算，1-bit 画面保持干净。
- **脏区**：登记「旧姿态 ∪ 新姿态」的**旋转包围盒**（`rSpriteRotBounds`），不再用保守外扩把整屏标脏。

### 8.4 性能优化（实测前后对比）

| 措施 | 说明 |
|---|---|
| `rSpriteRot` 与合成块求交 | 不相交的块直接返回，相交的只遍历相交部分（原来每块都跑完整包围盒） |
| 合成块 128×64 → **160×120** | 角色滑动时脏区可达 180×130，小块会切成 12 块、每块重跑一遍场景回调；放大后同样区域约 4 块（代价：缓冲 16 KB → 38 KB RAM） |
| 背景填充快路径 | 非过渡期把昼夜分支提到循环外，按「1 逻辑像素 = 2 屏幕像素」成对写入，省一半查表 |
| 脏区合并 | 单帧位移远小于精灵宽度时，合并成一个包围盒比两块分开更省 |

**实测（真机，`logs/64_bonk_final.log`，最新固件）**：
- 撞击链路 **5/5 命中**：`sim bonk 1` → `[BONK] dir=1 speed=399`；`sim bonk -1` → `dir=-1 speed=249`；`sim hardshake` → `speed=368`；`sim tilt 1` → `speed=60`；`sim tilt -1` → `speed=171`。
- 运动期帧率 **20.0 fps**、`commit` **10–27 ms**（优化前 9.9–14.8 fps / 100–127 ms）；静置 20.0 fps / 7–10 ms。
- 最慢的一帧是**昼夜溶解过渡**（整屏逐像素 Bayer 溶解，约 1 秒）：`commit` 94.5 ms / 12.9 fps，属于既有行为，不在倾斜/撞击路径上。
- 资源：**Flash 322,144 B（63%）**、静态 RAM **138,032 B（70.2%）**。
- **轴向修正验证**（`logs/69_axis_swap.log`）：平放时 `raw=(59,4,-1001)` → `tiltX=-0.01`（读 Y 轴）、`tiltY=0.10`（读 X 轴）；竖起设备时重力落在 X 轴上，`tiltX` 仍接近 0，角色不再滑动撞墙。
- **死区验证**（`logs/67_deadzone.log` / `logs/68_axis_deadzone.log`）：`sim tilt 0.45` → `bodyX=0.0 bodyDeg=0.0`（角色纹丝不动）；`sim tilt 0.55` → `bodyX=4.3 bodyDeg=2.0`；`sim tilt 1.0` → `bodyX=42 bodyDeg=20` 并撞框；`sim axisinv` 翻转后真实读数 `tiltX` 由 -0.07 变 +0.07。
- 回归：正面/负面/否定/程度副词/5 次升级/6 种手势全部正常（`logs/65_regress.log`）；冷启动恢复完全一致（`logs/66_coldboot.log`：写入 `growth=2 water=96 mood=94` → 重新烧录冷启动后读回同值）。

### 8.5 调试命令

```
sim <文本>          注入一句话走「情感判定 → 喂养」全链路（注意是 sim 直接跟文本，没有 sentence 关键字）
sim bonk <-1|1>    直接给一次 700 px/s 冲量（等价于用力摇晃的物理路径，不含表情/音效）
sim hardshake      触发完整的「用力摇晃」反应（眩晕表情 + 落叶 + 眩晕音 + 冲量）
sim tilt <-1..1>   持续倾斜（验证「贴边不连环撞」与过冲撞击）
sim axisinv        翻转倾斜轴手性（实机方向反了时用，不用重新烧录）
sim tiltinv        只反转「植物头」的摆动方向（不动整体滑动/倾斜）
status             状态行新增 sceneUs / tiles / maxCommitUs（合成耗时）与 bodyX / bodyDeg / tiltX（角色姿态）
```

### 8.6 已知限制

- 板载只有加速度计，**没有陀螺仪**：角色倾斜角由倾斜量驱动弹簧得到，不是真实角速度积分；快速甩动时会有相位滞后。
- **倾斜方向手性**仍需实机确认（`sim tiltinv` 可翻转）；离线预览按 `tiltX=+1 → 向右滑、顺时针歪` 渲染。
- 屏幕无法回读截图，旋转/撞击画面用 `tools/bonk_preview.py` 按固件同算法离线合成（`assets/art/bonk_day.jpg` / `bonk_night.jpg`）。
- 撞击动画的**观感**（星星位置、惊讶表情时长、连续撞击频率）只做了离线预览 + 串口验证，没有实机录像可对照；`BONK_MIN_SPEED` / `BONK_COOLDOWN_MS` 可按手感再调。

---

## 9. 语气（韵律）识别 —— 路线 3：听不懂字，但听得懂语气

### 9.1 为什么做这个

手机翻译 App 靠 50~500MB 的声学模型 + 语言模型 + 多麦降噪才能听懂整句；Wio Terminal 可用
Flash 184KB、可用 RAM 58KB，差三个数量级，**离线整句识别在这块板子上不可能**。
但「情绪喂养」真正需要的不是「你说了哪几个字」，而是「这句话是夸我还是骂我」——
这可以纯离线做到：宠物像猫狗一样，听不懂人话，但听得懂语气。

实测依据（真人录音，`logs/71_user_voice.log`）：4 次录音的 DTW top-3 距离全部挤在 **31~36**
（阈值 33），判别力几乎为零，其中「真棒」被判成「笨蛋」。所以语气不只用于"词听不懂时兜底"，
还用来给 KWS 做**歧义消解**和**阈值放宽**。

### 9.2 特征与参数（`prosody.cpp` 顶部集中可调）

| 特征 | 算法 | 参数 |
|---|---|---|
| 音高 f0 | 25ms 帧归一化自相关，滞后 18..100（444..80Hz），八度纠错取「第一个 ≥0.88×最大峰」，3 点中值滤波 | `PR_LAG_MIN/MAX`、`PR_OCTAVE_TOL` |
| 语调起伏 | 有声帧半音值的 p90−p10 | — |
| 语速 | 10ms 能量包络平滑后数局部极大值（音节核），最小间隔 120ms | `PR_SYL_MIN_GAP`、`PR_SYL_REL` |
| 响度 | 语音段内活跃帧平均 RMS | — |
| 停顿 | 语音段内不活跃帧占比 | `PR_MAX_GAP` |
| 削波 | ADC 码 ≤12 或 ≥4083 的样本占比 > 0.4% | `PR_CLIP_*` |
| 语音段 | 活跃帧聚类（间隔 >120ms 才断开），取能量最大的一段；段长 <80ms 或平均 RMS < 门限×1.25 判「没说话」 | `PR_MIN_ACTIVE`、`PR_MIN_OVER_GATE` |

情绪分 = 0.38·z音高 + 0.28·z起伏 + 0.16·z语速 + 响度项 − 吼叫惩罚 − 停顿惩罚（×0.9，裁剪到 ±1），
其中 z 分数全部**相对个人基线**（跨说话人鲁棒）：

- **响且有起伏 = 热情**（正）；**声音小 = 低落**（负）；**响而平直 = 吼叫**（负）——
  这是区分「开心」和「愤怒」的关键（两者音高都会升高，只有起伏与响度的组合能分开）。

### 9.3 判定流程

```
录音 2.4s ─┬─ KWS（MFCC+DTW）──┐
           └─ 语气特征 ─────────┼─ ① 词命中：0.70×词情感分 + 0.45×语气分
                                ├─ ①b 歧义消解：top1/top2 距离差 <2.5 且极性相反 → 按语气挑
                                ├─ ①c 阈值放宽：UNKNOWN 但距离 ≤ 33+4 且语气与该词同极性 → 接受
                                ├─ ② 首句无基线 → 「我在记住你的声音…再说一句」（只校准）
                                ├─ ③ 词没听懂但 |语气| ≥ 0.12 → 纯语气喂养
                                └─ ④ 削波 → 「声音太大啦 离我远一点」；否则「我没听清」
```

### 9.4 实测（`logs/73_prosody_final.log`，合成特征注入 + 静音录音）

| 场景 | 语气分 | 判定 | 宠物台词 | 数值变化 |
|---|---|---|---|---|
| 首句（无基线） | 0.00 | 校准 | 我在记住你的声音…再说一句 | 不喂养 |
| 开心（音高+20% 起伏+40% 响度+20%） | **+0.76** | TONE_ONLY / UP | 我听不懂词…但感觉到你很开心! | 水分+13 心情+12 成长+1（并升级） |
| 吼叫（响度+80% 起伏−30%） | **−0.43** | TONE_ONLY / SHOUT | 你好凶…我有点怕 | 心情−13 |
| 低落（音高−10% 起伏−40% 响度−40%） | **−0.76** | TONE_ONLY / SAD | 你听起来好累…抱抱你 | 心情−17 |
| 安静环境录音 | — | valid=0 | 我没听清…再说一次吧 | 不喂养、**不污染基线** |

离线自检（`tools/prosody_lab.py`）：特征随音高/语速/响度正确变化；四类典型语气符号全部正确；
纯底噪与「底噪+咔哒声」均判为没说话 ✅。

资源：Flash 333,820 B（65.7%）、RAM 142,724 B（72.6%），语气分析单次耗时约 15~30ms。

### 9.5 调试命令

```
prosody                 打印个人基线 + 最近一次语气特征
prosody reset           忘掉基线（下一句重新校准）
prosody set <f0> <var> <rate> <loud>   强制设定基线（调试）
sim prosody <f0> <var> <rate> <loud>   注入合成语气特征，走完整判定链路（不用真人说话）
dumpmic [step]          导出最近一次录音（CSV），配合 prosody_lab.py --pcm 分析
```

### 9.6 已知限制

- 首句只做校准不喂养；基线随时间缓慢跟随（|语气分| > 0.35 的强语气句不参与学习，防止被带偏）。
- 语调起伏受句子长短与内容影响，单句噪声较大；语气分因此偏保守，主要靠词级分定极性。
- 耳语/气声缺少基频，音高与起伏退化为基线值，只能靠响度与语速判断。
- 基线只存在 RAM，掉电后第一句需重新校准。

---

## 10. 功能菜单：喂养 / 番茄钟 / 闹钟 / 声音采样（最新一轮）

把「宠物」从单屏扩成四个小功能，全部围绕它展开，不是把手机 App 搬进板子。

### 10.1 入口与按键

| 按键 | 喂养主界面 | 菜单 | 番茄钟 | 闹钟 | 声音采样 |
|---|---|---|---|---|---|
| **C** | 打开菜单 | 返回喂养 | 回菜单 | 回菜单 | 回菜单 |
| **A / 摇杆按下** | 聆听（录音中再按=提前结束） | 进入选中项 | 开始/暂停 | 开/关 | 录音采样（只分析不喂养） |
| **B** | 夸奖演示 | — | 重置 | 立即试响 | 教当前词（个人声纹） |
| **摇杆 上/下** | — | 移动光标 | 切时长 15/25/45 | 时/分 ±1 | 选词 0..15 |
| **摇杆 左/右** | — | — | — | 切换「时 / 分」字段 | — |

> 原来 C 键的「责备演示」改用串口 `sim 你真讨厌`（C 要留给菜单）。

### 10.2 布局

功能面板是**左侧卡片**（逻辑 76×58），植物**让到右侧**继续卖萌，顶栏 HUD 和底部气泡照常显示——
所以任何时候宠物都在场，气泡尾巴会跟着植物走到右边。

```
┌──────────────────────────────┐
│ HUD 左胶囊 │ HUD 右胶囊      │  ← 阶段 / 水分 / 心情
│ MOOD 标签  │ OFFLINE ☀       │
│ ┌──────────────┐   ☁    ☀   │
│ │ 植物菜单 08:00│             │
│ │ 喂养         │      🌱     │  ← 面板在左，植物在右
│ │>番茄钟       │     ┌──┐    │
│ │ 闹钟         │     │盆│    │
│ │ 声音采样     │     └──┘    │
│ │ A进入 C返回  │             │
│ └──────────────┘             │
│  气泡：宠物台词（尾巴指向植物）│
└──────────────────────────────┘
```

离线预览（与固件同一套坐标/字库/调色板）：`assets/art/mockup_menu.png`、`mockup_pomo.png`、
`mockup_pomo_distract.png`、`mockup_alarm.png`、`mockup_sampler.png`、`mockup_pomo_night.png`、
合集 `assets/art/panels_sheet.jpg`（由 `tools/art_preview.py` 生成）。

### 10.3 三个功能怎么和宠物融合

- **番茄钟**（`apps.cpp`）：专注时植物「专心生长」，面板显示大号倒计时 + 进度条。
  - 每完成一个专注 = 喂一句正面话（`POMO_REWARD_SCORE 0.85`，走统一的 `applyEmotion()`：
    水分/心情/成长增加、存档、升级动画、开心音效），然后自动进入 5 分钟休息。
  - **专注期间摇一摇 = 分心**：倒计时暂停 10 秒、进度条变红、宠物喊「别晃我 我在专注」。
- **闹钟**（软时钟，板子没有 RTC 芯片）：到点植物唱歌（SND_ALARM 三连上行）、蹦跳、惊讶表情，
  气泡刷「起床啦! 起床啦!」。
  - A/OK/C = 停止（「早安!」），B = 贪睡 5 分钟（最多 3 次）。
  - **响满 60 秒没人理 = 被冷落**：心情 −6，宠物说「你居然没听见…」。
- **声音采样室**：只录音分析、**不喂养**，面板显示实时音量条 + 上一次的
  音高（Hz）/ 语调起伏（半音）/ 语速（音节每秒），标题右侧显示识别到的词；
  B 键可以现场教一个词（写入内部 Flash 的个人声纹区）。适合调试「我的语气为什么被判负面」。

### 10.4 持久化与资源

- 时钟 / 闹钟 / 番茄钟档位存在**内部 Flash 0x7C000 的独立 8KB 擦除块**（magic `APP1` + FNV-1a 校验），
  与宠物存档页（0x7E000）和个人声纹区（0x60000）互不干扰；`appsSave()` 写完立刻读回比对。
- 软时钟用 `millis()` 推进「当天秒数」，每 10 分钟落盘一次；**掉电后从存档时间继续走，需要重新校时**
  （串口 `clock HH:MM`，或在闹钟面板里调）。
- 串口验收命令：`menu` / `app <feed|menu|pomo|alarm|sampler>` / `apps` / `clock [HH:MM]` /
  `pomo <start|pause|reset|finish|distract|15|25|45>` / `alarm <on|off|set HH:MM|ring|stop|snooze>`。

### 10.5 真机实测（logs/80_menu_apps.log、logs/81_alarm_ignore.log）

| 项目 | 结果 |
|---|---|
| 固件体积 | Flash 343,748 B（67%）；RAM data 1,968 + bss 141,552 |
| 番茄钟 | `pomo 15` → `pomo start` → phase=1 remain=14:59；`pomo distract` → distractMs=10000 递减；`pomo finish` → `[FEED] result=POSITIVE score=0.850 mood=0->13` + `[POMO] focus done today=1` → 自动进休息 |
| 闹钟 | `alarm set 07:31` / `alarm on` / `alarm ring` → `[ALARM] ring start`；`alarm stop` → ringing=0，不扣心情 |
| 闹钟被忽略 | 响满 60 秒 → `[ALARM] ignored -> mood down`，mood 13→7，`[SAVE] tag=ALARM_IGNORED flash=1` |
| 配置落盘 | 每次 `appsSave` 打印 `save ok=1`（含写后读回校验），时钟 10:30 → 10:31 正常推进 |
| 帧率 | 常态 20.0 fps；面板内容变化时 14~19 fps（脏矩形只重画面板那几块） |

### 10.6 顺带修掉的问题

- `rText()` 新增 `asciiDy` 参数（默认 0 = 旧行为）：面板里中英混排时数字/字母下移 4px，
  和 16px 汉字视觉居中（原来数字是「飘」在汉字上沿的）。
- 面板高度 54 → 58 逻辑像素：原先底部按键提示行会溢出面板压到草地上。
- 字库补字时发现统计脚本把 `zh_charset.txt` **注释行**里的字也算进了「已有字库」，导致
  「中 / 上 / 重」等 5 个字漏生成；已修正口径并重新生成（223 → 228 字形），屏幕文字现在零缺字。

---

## 11. 退出对话：按一下 C 就走（本轮）

### 11.1 为什么改

对话一旦开始（聆听 → 识别 → 反应动画 → 升级动画）就只能干等，说错了、说了一半、懒得说完
都没法中途退出。之前试过「连按两次 A 退出」，实测有三个问题：

1. **快速连按会被吞掉**：识别是阻塞的（150~400 ms），这期间主循环读不到按键，
   两下按得太快，第二下整段丢失 → 判定失败。
2. **第一下有副作用**：聆听中第一下 A 是「提前结束并识别」，等于被迫先跑一遍识别，
   才有机会按第二下；识别结果可能已经喂进去了。
3. **要记时间窗**（800 ms），按慢了就变成「再按一次」，交互上很容易搞不清自己按了几下。

### 11.2 现在的规则（单键，无时间窗）

| 状态 | 按 **C** | 按 **A / 摇杆按下** |
|---|---|---|
| 聆听中 | **立刻取消**：这段录音直接丢掉，不识别、不喂养 | 提前结束并识别（原有手感不变） |
| 识别中（阻塞 150~400 ms） | **按住 C**：识别一结束就作废，不写日志不喂养 | — |
| 反应动画 / 升级动画 | **立刻回待机**（跳过动画，喂养结果已落盘不会丢） | 跳过动画，回待机 |
| 待机 / 睡眠 | 打开功能菜单（不变） | 开始说话 |

气泡提示同步改成 `我在听… 按C取消`（采样室 `采样中… 按C取消`、教词 `请说: xx 按C取消`）。

### 11.3 实现要点

- 主循环按键分支里，`keyC && talkInProgress()` 排在 `keyConfirm` 之前，优先级最高；
  `talkInProgress()` = 聆听 / 识别 / 反应 / 升级四种状态。
- `abortConversation()`：聆听中先 `audioStopRecording()` 丢录音 → `soundStop()` → `fxClear()`
  → 回 `APP_IDLE` → 气泡「好的 先这样」+ 点击音 → 整屏标脏重画。
- `cancelKeyHeld()`：识别是阻塞的，所以在 `kwsRecognize()` / `kwsTeachFromAudio()` 返回后、
  **应用结果之前**补查一次 C 键（8 ms 二次确认去抖），按着就 `abortConversation()` 直接 return，
  避免「已经喂了又退」。喂养 / 采样 / 教词三条分支都加了。
- 删掉了连按相关的 `gTalkExitArmed` / `gLastTalkKeyMs` / `TALK_EXIT_WINDOW_MS`，
  不再留两套判定。
- 验收钩子：串口 `sim cancelhold` 让**下一次**识别在结束时判定为「C 键按着」（只生效一次），
  用来在没有实体按键的情况下验证「识别中取消」这条路径。

### 11.4 真机实测（`logs/84_talk_cancel.log`、`logs/85_talk_cancel_recognize.log`）

| 场景 | 操作 | 日志 | 结果 |
|---|---|---|---|
| 聆听中取消 | `sim key a` → 0.6s 后 `sim key c` | `[TALK] aborted by user from=LISTENING` | 无 KWS、无喂养，直接回待机 |
| 动画中取消 | `sim 你真棒` → 0.4s 后 `sim key c` | `[TALK] aborted by user from=REACT` | 动画立刻打断，回待机 |
| 识别中取消 | `sim cancelhold` → 录音 → 提前结束 | `[TALK] cancelled during recognize` → `aborted from=RECOGNIZING` | 没有 `[KWS]` 行，growth/mood 不变 |
| 待机按 C | `sim key c` | `[APP] -> MENU` | 菜单照常打开，无回归 |
| 钩子只生效一次 | 取消后正常录一句 | `[KWS] status=TOO_SHORT` | 识别照常执行 |

固件 345,020 B（67%），已烧录。

---

## 12. 六个「奇思妙想」（本轮）

一句话概括：**它不只是被喂养，它开始有自己的世界、自己的声音、自己的花园、自己的秘密、自己的作息，还有自己的家族。**
六个功能共用一条原则——不增加页面、不增加数值、不联网，全部藏在已有交互的缝隙里。

菜单从 4 项变 5 项（喂养 / 番茄钟 / 闹钟 / 声音采样 / **家谱**）；5 行已占满面板，菜单底部的按键提示行去掉了。

### 12.1 心情调色板 —— 世界跟着心情变色

白天世界里所有颜色都来自 85 色调色板。我加了一层「颜色气质」：调色板常驻 RAM，
每帧按当前状态算三个参数（饱和度 / 色温 / 压暗），变化时才整屏重画一次。

| 状态 | 饱和度 | 色温 | 压暗 | 观感 |
|---|---|---|---|---|
| 开心 | ×1.25 | +0.55 暖 | 0 | 颜色更艳、阳光更黄 |
| 难过 | ×0.50 | −0.70 冷 | 0.08 | 褪色发灰、偏蓝 |
| 口渴 | ×0.80 | +0.35 暖 | 0.06 | 干燥发黄 |
| 睡觉 | ×0.70 | −0.30 冷 | 0.14 | 压暗偏冷 |
| 专注中 | ×0.85 | −0.35 冷 | 0.04 | 安静不抢戏 |
| 生态缸 | ×0.92 | — | 0.06 | 收一点，像摆件 |

夜晚是 1-bit 抖动渲染，不走调色板，所以**夜景不受影响**——这也是刻意的：夜里它本来就只有黑白。

实现：`renderer.cpp` 的 `gPalBase[]`（原始调色板）+ `palApplyLook()`（饱和度→色温→压暗，下标 0 透明色不动）
+ `rendererSetMoodLook()`（参数没变直接 return，不重复整屏重画）；主程序 `applyMoodLook()` 优先级 =
串口覆盖 > 生态缸 > 专注中 > 心情状态。

串口：`look <sat> <warm> <dim>`（强制覆盖，验收用）/ `look auto`。日志：`[LOOK] sat=1.25 warm=0.55 dim=0.00`。

### 12.2 语气回声 —— 它听不懂字，但会学你说话的样子

离线识别只有 16 个词，大部分话它听不懂。以前听不懂就只能说「这句话我还没学会…」。
现在它会把**你这句话的音高走向**哼回来：把有声帧的基频压成 8 段、减去整句均值、
吸附到五声音阶（避免哼成警报器），用 880 Hz 基准、每段 70 ms 唱出来。

- 默认只在**没听懂词**时哼（`gEchoAlways=false`）；串口 `echo always` / `echo miss` 可切换。
- 哼过的那一轮，反应音效让位（`gEchoPending`），不会两个声音叠在一起；升级 fanfare 例外。
- 采样室里录完也会哼一遍，当回放用。
- `prosodyContour()` 要求至少 3 个有声帧，否则不哼（没听清就不装懂）。

实测（`logs/88_echo_love.log`，`echo demo` 造 110→220 Hz 上扬合成人声走完整链路）：

```
[ECHO] demo voiced=60 f0=169.8 valid=1
[ECHO] notes=8 semis=-5.6 -3.7 -2.1 -0.4 1.0 2.3 3.5 4.7 | hz=659 659 739 880 880 987 987 1108
```

输入是 +12 半音的线性上扬，轮廓还原成 −5.6→+4.7（+10.3，中值滤波会压一点两端），
实际发出去的频率 659→1108 Hz 单调上升，五声音阶吸附生效。

> 顺带修了一个真问题：整段录音**没有静音帧**时，20 分位「噪声底」会等于语音本身，
> 门限被抬到比所有帧都高 → 有声帧数直接归零。现在门限不允许超过峰值 RMS 的一半（`prosody.cpp`）。

### 12.3 专注花园 —— 每完成一次专注，后景多一朵花

每完成一段专注，`gardenAdd()` 在草地上种一朵花，位置用线性同余伪随机并避开已有的花（8 次尝试），
满了（32 朵）顶掉最旧的一朵。**花色取上一句话的语气**：上扬=暖黄、吼叫=红、低落=紫、平静=白。
4 种花型（圆花 / 郁金香 / 小雏菊 / 高个子），画在植物之前——花盆会挡住它，显得花在盆后面。

花园页存在 **0x7C400**（magic `GRD1`，词频 16×u16 + 32 朵花 ≈ 172 B），
和时钟页（0x7C000）、祖先页（0x7C600）同属一个 8 KB 擦除块，`appsSave()` 一次擦块重写三页。

串口：`garden`（列出）/ `garden add [调色板下标]` / `garden clear`。
实测（`logs/87_six_features2.log`）：`pomo start` → `pomo finish` → `[GARDEN] +1 flower (tone=0) count=4 was=3`。

### 12.4 隐藏咒语 —— 好奇心被奖励

特定的词 × 特定的时间/状态 = 特殊反应。命中就 `return`，不走普通喂养（不加分也不扣分）。

| 咒语 | 条件 | 反应 |
|---|---|---|
| 晚安 | **夜里**说 | 真的去睡 + 「晚安…我会梦见你」+ 呼噜声（白天说晚安当普通句子） |
| 安静 | 任何时候 | 屏住呼吸 3 秒，角色定在中心帧一动不动 + 「嘘…」 |
| 喜欢你 | **连续三次** | 14 颗爱心雨 + 「我也最喜欢你!」（中间插别的话会清零连击） |
| 你好 | **开机后第一次** | 「你好呀! 我叫小芽」+ 星星 |
| 加油 | 任何时候 | 8 颗星 + 升调提示音，然后照常喂养 |

串口：`spell <词>` 直接试（跳过识别）。实测：`[SPELL] first hello` / `[SPELL] hush 3s` /
`[SPELL] love rain`（第 3 次）都命中；`spell 晚安` 白天返回 `no match`（符合设计）。

### 12.5 生态缸待机 —— 闲置时退成慢节奏摆件

2 分钟没有任何互动（按键 / 体感 / 喂养都算）且停在喂养界面 → 进入生态缸：
**隐藏 HUD、气泡、面板**，只留世界 + 植物 + 蜗牛；蜗牛每 45 秒从左边慢慢爬过一次（爬 25 秒走完 150 px），
待机气泡不再冒泡。任何互动立刻退出并整屏重画。

实现：`noteInteract()` 刷新计时并退出；`ecoUpdate()` 判进入 + 算蜗牛位置；
`appDrawScene()` 在粒子之后 `if (gEcoMode) { drawSnail(); return; }`。

串口：`eco on`（立刻进入）/ `eco off`。实测：`[ECO] force enter` → `[ECO] force exit` 正常。

### 12.6 跨代传承 —— 留下记得它的种子

菜单新增「家谱」。长按 B 满 2 秒 = **移栽归档**：

1. 把当前这株记成一条祖先记录：代数、阶段、成长、心情、正面次数、对话总数、
   **最常听到的词**（`wordCountFav()`，来自 KWS 识别成功计数）、名字、**16×16 剪影**（`rSpriteSilhouette16()` 按 3×3 取中心点降采样）。
2. 写进 **0x7C600**（magic `ANC1`，最多 8 代 ≈ 428 B），满了丢最旧。
3. 词频清零 → `petResetAll()` → 新的一株从种子开始，气泡「第 N 代 开始了…」。

开机第一次待机，如果已经有上一代，它会说「我妈妈爱听「xxx」」——记忆就这样传下去。
家谱面板最多显示最近 4 代的剪影（左旧右新），上下键翻，光标高亮，下方显示「第 N 代 名字 / 爱听「词」」，
长按 B 时底部出现进度条。

> **安全提示**：归档会清空当前宠物（阶段、成长、对话记录）并开始下一代，不可撤销。
> 验证请用串口 `lineage archive dry`（只打印不落盘不重置）。真机验收时**没有**对当前这株执行真归档。

串口：`lineage`（列出）/ `lineage archive dry` / `lineage fake`（写一条假记录，不动宠物）/ `lineage reload`（从 NVM 读回验证）/ `lineage clear`。

实测（`logs/86_six_features.log`）：`[LINEAGE] archive gen=1 stage=4 name=小芽 fav=- x0 talks=41 (dry run)`，
归档后 `lineage` 仍是 `count=0`，宠物状态未变 ✓。

### 12.7 本轮改动清单

| 文件 | 改动 |
|---|---|
| `config.h` | 第 11 段：`LOOK_*` / `ECHO_*` / `GARDEN_*` / `ECO_*` / `LINEAGE_*`；`MENU_ITEM_COUNT` 4→5 |
| `renderer.h/.cpp` | `gPalBase[]` + `palApplyLook()` + `rendererSetMoodLook/GetMoodLook` + `rSpriteSilhouette16()` |
| `prosody.h/.cpp` | `gLastVoiced` + `prosodyContour()`；门限兜底（连续语音不再被判成没说话） |
| `sound.h/.cpp` | `soundPlayEcho(freqs, durs, n)` |
| `apps.h/.cpp` | 花园 / 祖先 / 词频接口；`GardenPage`@0x7C400、`LineagePage`@0x7C600；`appsSave()` 三页同写；`Ancestor.hours`→`talks` |
| `EmotionPlant.ino` | 六个功能的运行状态与实现、菜单第 5 项、家谱面板与长按归档、10 条新串口命令 |
| `generated/zh_font.h` | 234 → **252** 个字形（补：家谱小豆团阿绿第代祖移栽留忆梦嘘叫妈） |

### 12.8 顺手修掉的两个真问题

**① 昼夜模式在暗光下来回切（屏幕闪 + 帧率腰斩）**

原来的判定是「光敏 ≤ 20 就是夜里」，没有任何回差。房间偏暗时读数在 18~23 之间抖动，
于是白天/夜晚每 200~400 ms 切一次——**实测 20 秒切了 71 次**，每次切换都要走一遍 Bayer 溶解过渡 + 整屏重画，
屏幕在彩色和黑白之间闪，帧率从 20 掉到 10。

改成**施密特触发器 + 最短停留**：

- 已经是夜里 → 要 `> 阈值+回差`（>25）才回白天；是白天 → 要 `≤ 20` 才进夜里；
- 刚切换过 → 3 秒内不再切（`MODE_MIN_DWELL_MS`）。

实测（`logs/94_mode_hysteresis.log`）：同样暗光环境下 28 秒只切 2 次（开机 1 次 + `sim mode day` 1 次），
帧率稳定 **20.0 fps**。

**② 生态缸蜗牛的 4 秒延迟被无符号下溢吃掉**

`gSnailStartMs` 在「进入生态缸后 4 秒」，而 `now - gSnailStartMs` 是无符号减法，差值为负时会下溢成巨大值，
直接触发「本轮周期结束」并把蜗牛重置到起点——结果蜗牛一进生态缸就出现。
改成先判符号再算差值，并且出发前蜗牛不在画面里。实测：`[ECO] enter` → 4.0 秒后 `[ECO] snail enter`。

固件 **354,380 B（69%）**，已烧录。

> **注意**：21:20 那次烧录失败时闪存被整体擦除，**宠物存档（0x7E000）一起没了**——
> 设备现在是从种子重新开始（阶段 0、成长 0、对话 0）。花园、祖先、时钟等页面同样回到初始。
> 最后一次成功日志里的数值是：开花（阶段 4）、成长 25、正面 25 / 负面 16、水 100、心情 100；
> 需要的话可以按这组数值恢复（需要加一条串口命令）。

---

## 13. 体感再加四种：粒子重力场 / 画圈旋风 / 摇篮哄睡 / 三连击（本轮）

原有的体感是「倾斜滑移撞边框、轻敲、双击、抚摸、翻转、举高、摇晃」。这一轮在**不增加任何硬件**的前提下
又加了四种动作，全部靠板载 LIS3DH 一颗三轴加速度计还原。

### 13.1 四个新动作

| 动作 | 判定 | 反应 |
|---|---|---|
| **倾斜（任意方向）** | 已有倾斜量 `sensorsTiltX()` | **粒子重力场**：屏幕上飘着的叶子/花瓣/星星往低处加速滑（限速 ±90 px/s） |
| **画圈** | 倾斜向量在屏幕平面内连续旋转满 1 圈 | **旋风**：整株绕盆底转 360°（900 ms，smoothstep 缓入缓出）+ 三批叶子螺旋飞出 + 8 音上行滑音 + 心情 +2 |
| **慢慢左右摇** | 每次换向间隔 0.6~2.2 秒、连续 4 次 | **哄睡**：直接入睡 + 勃拉姆斯摇篮曲 13 音 + Zzz + 心情 +2 |
| **连敲三下** | 窗口内第 3 次轻敲 | **晕**：眩晕表情 + 6 个星星 + 横向晃一下 + 「别敲啦」 |

### 13.2 事件位必须扩到 16 位

`sensorsUpdate()` 原来返回 `uint8_t`，8 个事件位刚好用满（`SEV_SHAKE / SEV_HARD_SHAKE / SEV_TAP /
SEV_DOUBLE_TAP / SEV_PET / SEV_FLIP / SEV_UNFLIP / SEV_LIFT`）。新增三位根本塞不进去，所以：

- 枚举里加 `SEV_SPIN=1<<8`、`SEV_ROCK=1<<9`、`SEV_TRIPLE_TAP=1<<10`；
- `sensorsUpdate()` 返回值改 `uint16_t`；
- `.ino` 里 `uint8_t sev` 同步改 `uint16_t`。

**这一步漏改任何一处，新事件都会被静默截断**（编译不报错，只是永远不触发）。

### 13.3 没有陀螺仪，怎么认出「画圈」

板载只有加速度计。但把设备朝一个方向连续倾斜一圈时，**重力在屏幕平面内的投影会跟着转一整圈**，
所以用 `atan2` 还原角度、累加带符号角度差即可：

```cpp
float sx = gGy * gAxisSign / TILT_FULL_G;   // 与 sensorsTiltX 同轴
float sy = gGx / TILT_FULL_G;               // 与 sensorsTiltY 同轴
float ang = atan2f(sy, sx);
// 跨 ±π 时取最短的那一侧，再累加
if (d >  π) d -= 2π;  else if (d < -π) d += 2π;
gSpinAccum += d;
```

- 倾斜幅度要 >`SPIN_MIN_TILT 0.35` 才计入轨迹（太小说明手没在画圈）；
- 累计满 `SPIN_TURNS 1.0` 圈触发，留 0.02 rad（≈1°）余量，避免「正好一圈」被浮点误差卡住；
- 轨迹中断超 `SPIN_WINDOW_MS 1500` 清零。

### 13.4 摇篮 vs 抚摸：只差「快慢」

两个动作都靠左右来回倾斜，区别只有节奏：

| | 抚摸 | 摇篮 |
|---|---|---|
| 最小倾斜幅度 | `0.25` | `0.12`（更轻） |
| 每次换向间隔 | 1.6 秒内来回 3 次（快） | `0.6~2.2` 秒（慢） |
| 连续次数 | 3 | 4 |

分发时**同一拍里 `SEV_PET` 优先于 `SEV_ROCK`**，因为一次快抚必然也满足摇篮的单次间隔条件。

### 13.5 顺手修掉的真问题：画圈的「延迟触发 + 残留误触发」

第一版判定有个隐蔽 bug。`gSpinLastMs` 只要倾斜幅度够大就刷新，于是一圈画完、把设备**斜着定住不动**时：

- 窗口永不过期 → 累计角一直留在 2π 附近；
- 之后随便来一次抖动（哪怕是 `sim grav off` 造成的重力跳变）就把累计角推过线 → **莫名其妙触发旋风**。

实测就是证据（`logs/97_gyro.log`）：8 步注入完一圈重力向量**没有**触发，反而是 1.4 秒后的
`sim grav off` 把它顶过了线。

改法三条：

1. **只有角度真的在变**（`fabsf(d) > 0.01f`）才刷新窗口——定住不动就会过期清零；
2. 倾斜太小（轨迹中断）时**同时清零累计角**，不留残留；
3. 触发阈值留 1° 余量。

修完（`logs/98_gyro2.log`）：画圈过程中 **7.73 s 就触发**，`sim grav off` 之后不再误触发 ✓。

### 13.6 真机实测

| 验收项 | 日志 | 结果 |
|---|---|---|
| 画圈（注入 8 步 × 45° 重力向量） | `logs/98_gyro2.log` | `[SPIN] start`，画圈中触发，off 后无残留触发 ✓ |
| 摇篮（注入 6 次 ±0.25 慢摇，间隔 0.9 s） | `logs/99_rock.log` | `[ROCK] already asleep, lullaby again` ✓（当时已因 `sim rock` 入睡） |
| 三连击 / 旋风 / 摇篮的强制触发 | `logs/97_gyro.log` | `[TAP] triple` / `[SPIN] start` / `[ROCK] lullaby -> sleep` 全部触发 ✓ |
| 粒子重力场（`fx dump` 对比两组） | `logs/100_fxgrav.log` | 倾斜组 vx：-2.9 → -79.7 → **-90.0（限速生效）**；对照组保持原始 -2.8 ✓ |
| 粒子与角色同向 | 同上 | 倾斜 `gy=0.5` → `tiltX=-0.83`、角色 `bodyX=-30`、粒子 vx 为负 —— **同向** ✓ |

固件 **358,492 B（70%）**，已烧录。

### 13.7 本轮改动清单

| 文件 | 改动 |
|---|---|
| `config.h` | `SPIN_*`（最小倾斜/圈数/窗口/时长/奖励/冷却）、`ROCK_*`、`FX_GRAV_PX 160` |
| `optional_sensors.h/.cpp` | 事件枚举扩 `uint16_t` + 三位新事件；轻敲改连击计数；新增「8) 画圈」「9) 摇篮」；`sensorsSetGravOverride()` |
| `renderer.h/.cpp` | `fxSetGravity()` + 重力积分及限速；`fxDump()` 验收用粒子快照 |
| `sound.h/.cpp` | `SND_LULLABY`（勃拉姆斯摇篮曲开头 13 音）、`SND_SPIN`（8 音上行滑音） |
| `EmotionPlant.ino` | `appSpin/appRock/appTripleTap`、三条台词表、`sev` 改 16 位、`appRender` 粒子重力场与旋风动画、4 条新串口命令 |
| `generated/zh_font.h` | 252 → **266** 个字形（补：转圈晕呼摇舒服敲咚轮廓短，哼） |

### 13.8 已知限制

- **绕屏幕法线的纯自旋检测不到**：加速度计只能感知重力方向，不感知角速度。必须「倾斜着画圈」。
- **粒子重力场只接了水平轴**：垂直轴（上下倾斜）方向没有实机标定依据，先不接，避免反直觉。
- 三条验收命令（`sim spin` / `sim rock` / `sim triple`）和 `sim grav`、`fx dump` **还没写进 `help` 输出**，
  接手时可顺手补在 `cliHelp()` 里。

### 13.9 存档丢失（仍未恢复）

这次掉线事故把闪存整体擦了，宠物从种子重新开始。花园、祖先、时钟页面同样归零。
最后一次成功日志的数值是：开花（阶段 4）、成长 25、正面 25 / 负面 16、水 100、心情 100 ——
想要恢复需要加一条串口命令（例如 `stats set <stage> <growth> <pos> <neg> <water> <mood>`），目前还没做。
