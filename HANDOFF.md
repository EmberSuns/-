# 交接文档：Wio Terminal「情绪喂养」赛博宠物

> 写给接手的 AI/开发者。读完这份 + `README.md`，你应该能在 10 分钟内编译烧录，30 分钟内定位任何一块代码。
> 最后更新：2026-12-23。固件 **358,492 B / 70%**，已烧录，四项新体感已真机验收。

---

## 0. 一句话说清这是什么

一块 **Seeed Wio Terminal**（SAMD51 + 320×240 TFT + 麦克风 + 光敏 + LIS3DH 三轴加速度计 + 蜂鸣器 + 五向键 + 三个侧键）
跑的一个**桌面宠物**：你对它说话 → 片上离线识别 16 个词 + 分析语气 → 打分变成「心情/成长/水」→ 长成一株会开花、会睡觉、会撒娇的植物。
没有云、没有 Wi-Fi、没有 App，全部在片上跑，掉电存档在内部 Flash。

**核心约束（决定了所有设计）**：Flash 只有 507,904 B 可用，RAM 192 KB，没有陀螺仪，没有 SD 卡（代码支持，但用户没插）。

---

## 1. 五分钟跑起来

```bash
cd "/Users/aoteman/wio宠物"

# ① 编译（首次或改了 include/库之后，要先清缓存）
rm -rf build/sketch build/libraries build/*.cache build/build.options.json
arduino-cli compile --fqbn Seeeduino:samd:seeed_wio_terminal \
  --libraries firmware/libraries --build-path build firmware/EmotionPlant

# ② 烧录（端口名每次插拔都可能变，先 ls 一下）
ls /dev/cu.usbmodem*          # 例如 /dev/cu.usbmodem1201
arduino-cli upload -p /dev/cu.usbmodem1201 \
  --fqbn Seeeduino:samd:seeed_wio_terminal --build-path build

# ③ 串口调试（115200 8N1；用项目自带脚本，别用 minicom 抢端口）
.venv/bin/python tools/serial_capture.py --out logs/xx.log --script /tmp/xx.txt
```

`/tmp/xx.txt` 是行脚本，格式：

```
wait:2.0          # 等 2 秒
send:status       # 发一行命令
play:/tmp/a.wav   # 播一个 wav 给麦克风（测语音）
listen:/tmp/a.wav # 同 play，但播完立刻 listen 录音识别
```

**不要**用 `screencapture` 之类的东西读屏——LCD 没有定义 `TFT_MISO`，**帧缓冲无法回读**，验证一律靠串口日志 + `fx dump` 这种数值快照。

工具链：`arduino-cli 1.5.1`、核心 `Seeeduino:samd 1.8.6`、FQBN `Seeeduino:samd:seeed_wio_terminal`。
Python 侧用项目自带的 `.venv`（`.venv/bin/python`，已装 Pillow / pyserial / numpy）。**移动过目录但实测仍可用**。

---

## 2. 目录结构

```
wio宠物/
├── README.md                  ← 主文档，13 章，按「功能 → 实现 → 实测日志」组织。先读它。
├── HANDOFF.md                 ← 本文件（交接用）
├── firmware/
│   ├── EmotionPlant/          ← 主固件（一个 .ino + 12 个模块）
│   │   ├── EmotionPlant.ino   ← 约 3450 行：状态机、按键、渲染编排、体感反应、串口 CLI
│   │   ├── config.h           ← 所有可调参数（11 段，每段按功能分组，改行为先来这里）
│   │   ├── optional_sensors.cpp ← 光敏 + LIS3DH，所有体感判定都在这里
│   │   ├── renderer.cpp       ← 脏矩形渲染器 + 昼夜双模式合成 + 精灵旋转/剪影 + 粒子
│   │   ├── speech_recognizer.cpp ← MFCC + DTW 离线 KWS（16 词）
│   │   ├── prosody.cpp        ← 语气（韵律）分析
│   │   ├── sentiment.cpp      ← 中文词典情感打分
│   │   ├── pet_state.cpp      ← 宠物数值（阶段/成长/水/心情）
│   │   ├── apps.cpp           ← 番茄钟 / 闹钟 / 花园 / 家谱（独立 Flash 页）
│   │   ├── sound.cpp          ← 蜂鸣器音序表
│   │   ├── storage.cpp        ← 存档（SD 卡优先，无卡落内部 Flash）
│   │   ├── audio_sampler.cpp  ← 声音采样模式
│   │   ├── nvm_util.h         ← 内部 Flash 页读写小工具
│   │   ├── online_asr.cpp     ← 预留（未启用，无网络）
│   │   └── generated/         ← 所有美术与字模的头文件（脚本生成，别手改）
│   └── libraries/             ← 本地依赖库
├── tools/                     ← Python 工具链
│   ├── serial_capture.py      ← 串口录制 + 脚本化验收（最重要）
│   ├── gen_fonts.py           ← 字库生成（Unifont → 16×16 点阵）
│   ├── zh_charset.txt         ← 中文字符集清单（加台词必须同步这里）
│   ├── art_source.py / art_world.py / art_preview.py ← 美术生成
│   ├── make_ui_mockup.py / make_preview_sheet.py     ← 效果图
│   ├── make_kws_templates.py  ← KWS 模板生成
│   ├── prosody_lab.py         ← 语气特征离线实验台
│   ├── motion_preview.py / bonk_preview.py          ← 物理/体感动画预览
│   └── acceptance_test.py     ← 综合验收脚本（部分段落从未执行，见第 7 节）
├── logs/                      ← 67 份实测日志，文件名带序号，README 里逐条引用
├── assets/art/                ← 生成的美术 PNG + 界面 mockup（可复现）
├── .staging/                  ← Unifont 源文件（gen_fonts.py 依赖，别删）
├── .venv/                     ← Python 环境
├── build/                     ← arduino-cli 构建产物（可删，会自动重建）
├── dist/                      ← 打包的 MVP zip
└── legacy/art_v1/             ← 初版美术（已废弃，仅存档）
```

---

## 3. 架构与数据流

```
麦克风 ─► 2.4s 录音 ─► 预处理(预加重/分帧/汉宁) ─► FFT256 ─► Mel 20 带 ─► DCT ─► MFCC+Δ
                                                                                  │
                                            ┌─────────────────────────────────────┤
                                            ▼                                     ▼
                                    DTW 匹配 16 词模板                    prosody.cpp 语气特征
                                    (内置模板 + 个人模板)               (F0/方差/语速/响度)
                                            │                                     │
                                            └──────────► sentiment.cpp ◄───────────┘
                                                     中文词典情感打分
                                                          │
                                                          ▼
                                                  pet_state.cpp 数值
                                        (成长/水/心情/阶段 0~4/正面负面计数)
                                                          │
                        ┌─────────────────────────────────┼──────────────────────────────┐
                        ▼                                 ▼                              ▼
                  renderer.cpp 动画                  sound.cpp 音效              storage.cpp 存档
              (脏矩形→屏幕块→场景→DMA)         (蜂鸣器音序表)          (SD 卡 / 0x7E000 Flash)
```

**每帧（目标 20 fps）**：`appRender()` → `ambientUpdate()` → `fxSetGravity()` → `fxUpdate()` →
`applyMoodLook()` → 旋风角度 → 场景回调 `appDrawScene()` → `rendererCommit()`（脏矩形块推送 + DMA）。

---

## 4. 硬件事实（这几条决定了什么能做、什么做不了）

| 事实 | 后果 |
|---|---|
| **只有 LIS3DH 加速度计，没有陀螺仪** | 测不到角速度。「画圈」只能靠重力在屏幕平面的投影旋转来还原；**绕屏幕法线的纯自旋检测不到** |
| **LCD 无 `TFT_MISO`** | 帧缓冲无法回读 → **不能截图验证**，只能用 `fx dump` 之类打数值 |
| **没有网络** | `online_asr.cpp` 是死代码；识别只能靠片上 MFCC+DTW |
| **Flash 上限 507,904 B**（镜像从 0x4000 起） | 已用 70%，美术/字库都要省着放。加功能前先看余量 |
| **RAM 192 KB，已用 87.4%** | `data 2,016 + bss 169,788 = 171,804 B`，**只剩约 24 KB**。KWS 前端查表就占 ~10 KB（`gMelFB`），**加大数组/缓存前必须先用 `arm-none-eabi-size build/*.elf` 算清楚**，溢出不会编译报错，只会运行时崩 |
| **麦克风只能听「人对着设备说话」** | 录音 2.4 s，靠静音检测切句；远处/噪声大就识别不了 |

### 内部 Flash 分区（**同一个 8 KB 擦除块里的页要一起重写**）

| 地址 | 内容 | 谁管 |
|---|---|---|
| `0x60000` | 个人声纹模板（3 个 8 KB 块） | `speech_recognizer.cpp` |
| `0x7C000` | 时钟 / 闹钟 / 番茄钟 | `apps.cpp` |
| `0x7C400` | 专注花园 + 词频统计 | `apps.cpp` |
| `0x7C600` | 历代祖先家谱 | `apps.cpp` |
| `0x7E000` | 宠物存档（成长/水/心情/阶段） | `storage.cpp` |

`0x7C000 / 0x7C400 / 0x7C600` 三页必须由 `appsSave()` **一起写**，单独擦一页会把同块另两页的数据一起擦掉。

---

## 5. 串口命令全表（最常用的调试入口）

连 115200 后敲 `help` 有部分列表。**以下才是完整可用的**：

### 状态与调试
| 命令 | 作用 |
|---|---|
| `status` | 打印状态 + 帧率 + 存储统计（最常看的就是这条） |
| `accel` | 打印原始加速度 + 倾斜/合加速度/翻转/失重判定 |
| `prosody` / `prosody reset` | 看语气基线与上一句特征 / 忘掉基线 |
| `dumpmic [step]` | 把上一次录音导成 CSV（喂 `tools/prosody_lab.py`） |

### 语音
| 命令 | 作用 |
|---|---|
| `listen` | 立刻录 2.4 s 并离线识别 |
| `teach <0..15>` | 录一个个人声纹模板（提升这个词的识别率） |
| `teach clear` | 清空内存里的个人模板 |
| `sim <句子>` | 跳过语音，直接把一句话喂进情感/喂养链路（测文本反应最快的方式） |
| `sim prosody <f0> <var> <rate> <loud>` | 注入合成语气特征 |

### 体检感（不用真动设备）
| 命令 | 作用 |
|---|---|
| `sim shake` / `hardshake` | 轻摇 / 猛摇 |
| `sim tap` / `dtap` / **`triple`** | 单击 / 双击 / **三连击** |
| `sim pet` / **`rock`** | 抚摸 / **摇篮哄睡** |
| `sim flip` / `unflip` / `flipauto` | 倒立 / 回正 / 交回传感器 |
| `sim lift` / `land` | 失重 / 落地 |
| `sim **spin**` | **画圈旋风** |
| `sim tilt <-1..1\|auto>` | 强制倾斜（验证摆动与视差方向） |
| `sim **grav <gx> <gy>\|off**` | **直接注入重力向量**（验证画圈/摇篮判定，不用真动设备） |
| `sim axisinv` / `tiltinv` | 运行时翻转倾斜手性 / 只翻植物头摆动方向 |
| `fx dump` | **打印所有存活粒子的坐标与速度**（验证粒子重力场） |

### 界面与功能
| 命令 | 作用 |
|---|---|
| `menu` / `app <feed\|menu\|pomo\|alarm\|sampler\|lineage>` | 开菜单 / 切到某个子界面 |
| `apps` | 打印番茄钟/闹钟/时钟状态 |
| `clock [HH:MM]` | 看/设软时钟 |
| `pomo <start\|pause\|reset\|finish\|distract\|15\|25\|45>` | 番茄钟 |
| `alarm <on\|off\|set HH:MM\|ring\|stop\|snooze>` | 闹钟 |
| `look <sat> <warm> <dim>` / `look auto` | 强制心情调色板参数 / 交回自动 |
| `echo demo\|always\|miss` | 语气回声演示 |
| `garden [add N\|clear]` | 花园 |
| `lineage [archive dry\|fake\|reload\|clear]` | 家谱（`dry` 只打印不落盘） |
| `eco on\|off` | 生态缸待机 |
| `spell <词>` | 触发隐藏咒语（晚安/安静/喜欢你/你好/加油） |
| `sim mode <day\|night\|auto>` / `sim light <raw\|auto>` | 昼夜模式 / 光敏 |
| `sim sleep` / `sim wake` | 强制睡/醒 |
| `sim advance <秒>` | 快进荒废计时（6 小时宽限 + 60 秒 tick） |
| `save` / `reset` | 立刻存档 / 恢复默认数值 |

> ⚠️ **`reboot` 命令和物理 RESET 都不要用**（见第 8 节血泪教训）。冷启动验证一律走 `arduino-cli upload`。

---

## 6. 现在已经做完并真机验收的

| # | 功能 | 验收证据（logs/） |
|---|---|---|
| 1 | 离线 16 词 KWS（MFCC+DTW）+ 个人声纹 + 掉电保存 | `7x`、`docs/kws_validation.md` |
| 2 | 中文词典情感打分 + 否定/程度副词 | `6x` |
| 3 | 语气（韵律）分析 + 门限兜底 | `73_prosody_final.log` |
| 4 | 昼夜双模式像素美术（同一套几何，白天 85 色 / 夜晚 1-bit） | `5x`、`assets/art/*` |
| 5 | 脏矩形渲染器 + 精灵旋转/剪切/剪影 + 粒子，稳定 20 fps | `4x`~`95` |
| 6 | 体感：倾斜滑移撞边框、轻敲、双击、抚摸、翻转、举高、摇晃 | `6x` |
| 7 | 功能菜单：喂养 / 番茄钟 / 闹钟 / 声音采样 | `80`、`81` |
| 8 | 按一下 C 退出对话（单键无时间窗） | `84`、`85` |
| 9 | **心情调色板**（六套色：开心/难过/口渴/睡觉/专注/生态缸） | `86`、`87` |
| 10 | **语气回声**（8 段音高轮廓吸附五声音阶，听不懂词时哼） | `88` |
| 11 | **专注花园**（每次专注开花，花色取上一句语气） | `86`、`89` |
| 12 | **隐藏咒语**（晚安/安静/连说三次喜欢你/首次你好/加油） | `88`、`89` |
| 13 | **生态缸待机**（2 分钟无交互藏 HUD + 蜗牛每 45 s 爬过） | `91`、`92`、`93` |
| 14 | **跨代传承**（长按 B 2 s 归档剪影 + 最常听到的词） | `89`、`90` |
| 15 | 昼夜模式施密特回差修复（暗光下 20 秒切 71 次 → 28 秒切 2 次） | `94_mode_hysteresis.log` |
| 16 | 生态缸蜗牛 4 秒延迟修复（无符号下溢） | `92_eco_snail_fixed.log` |
| 17 | **粒子重力场**（倾斜时粒子往低处滑，限速 ±90 px/s） | `100_fxgrav.log` |
| 18 | **画圈旋风**（整株转 360°，smoothstep，+2 心情） | `98_gyro2.log` |
| 19 | **摇篮哄睡**（慢摇 4 次 → 入睡 + 摇篮曲） | `99_rock.log` |
| 20 | **三连击晕**（第 3 下轻敲 → 眩晕 + 星星） | `97_gyro.log` |

---

## 7. 没做完的 / 已知问题（接手优先看这里）

### 7.1 宠物存档丢了，还没恢复
一次烧录失败导致设备掉线，重进 bootloader 后**闪存被整体擦除**，宠物存档（0x7E000）一起没了。
现在设备是**从种子开始**（阶段 0、成长 0、对话 0），花园/祖先/时钟页面同样归零。

最后一次成功日志的数值：**开花（阶段 4）、成长 25、正面 25 / 负面 16、水 100、心情 100**。
要恢复需要新增一条串口命令（如 `stats set <stage> <growth> <pos> <neg> <water> <mood>`），目前没做。

### 7.2 `help` 输出缺 5 条新命令
`sim spin` / `sim rock` / `sim triple` / `sim grav` / `fx dump` 都能用，但没写进 `cliHelp()`。
顺手补上即可（都在 `EmotionPlant.ino` 的 `cliHelp()` 里）。

### 7.3 体感的方向手性，只有部分经过真人标定
- `TILT_AXIS_SIGN = -1`（左右手性）与「竖起来不再滑动」——用户**至今没有确认过**。
- 画圈的轴映射（`sx = gGy*gAxisSign`、`sy = gGx`）是从既有 `sensorsTiltX/Y` 推断的，**真机画圈方向未实测**。
- 粒子重力场**只接了水平轴**：垂直轴（设备前后倾）没有实机标定，故意没接，不要盲目补。

验证方法：`sim grav 0 0.5` → 看 `status` 里 `bodyX` 与 `fx dump` 的粒子 `vx` 是否**同向**（本次实测同向 ✓）。
方向反了就 `sim axisinv` 运行时翻转，不用重新烧录。

### 7.4 语气判定「开心被判成负面」
用户明确反馈过。第一轮权重修正是基于合成特征，**没有真人标定数据**。要做的话：
`dumpmic` 导出真实录音 → `tools/prosody_lab.py` 离线调权重 → 回填 `prosody.cpp`。

### 7.5 `tools/acceptance_test.py` 的 07c 段（撞边框）从未执行
其它段跑过。要用的话先读脚本确认它的前置条件。

### 7.6 真实手感未验
画圈、慢摇、三连击的**判定逻辑**都用注入验证过了，但**用户手动做这些动作**时的手感（阈值是否合适、
会不会误触发）还没经过长期使用检验。如果用户抱怨"画不出来"或"老是自己转"，优先调
`config.h` 里的 `SPIN_MIN_TILT` / `SPIN_TURNS` / `ROCK_MIN_PERIOD_MS` / `ROCK_FLIPS`。

---

## 8. 踩过的坑（改代码前必读）

### 8.1 千万不要复位设备
用户明确禁止 `reboot` 命令、`NVIC_SystemReset`、物理 RESET。原因是 21:20 那次烧录失败后设备从 USB 掉线且黑屏，
用户手动连按两下 RESET 进 bootloader 才救回来，代价是**闪存被整体擦除**。
冷启动/持久化验证一律用 `arduino-cli upload` 重新烧录。

### 8.2 事件位扩宽必须三处同步
`SensorEvent` 从 8 位扩到 16 位时，`sensorsUpdate()` 返回值和 `.ino` 里的 `sev` 变量必须一起改。
漏一处**编译不报错**，只是新事件永远不触发。

### 8.3 无符号减法会下溢
`now - gSomeStartMs` 里如果 `gSomeStartMs` 是「将来时刻」，差值下溢成巨大值，条件立刻成立。
蜗牛延迟就是这么坏的。**先判符号再算差值**。

### 8.4 昼夜模式必须带回差
只判断「光敏 ≤ 20 就是夜里」会让屏幕在暗光下疯狂切换（实测 20 秒切 71 次，帧率 10）。
现在是施密特触发器（进夜 ≤20、回昼 >25）+ `MODE_MIN_DWELL_MS 3000`。

### 8.5 加中文台词必须走字库流程
中文只能用 `generated/zh_font.h` 里的字形（现 256→**266** 个）。漏字会在屏幕上显示成空白/方块。
流程：

```bash
# ① 把新汉字追加到 tools/zh_charset.txt
# ② 重新生成字库
.venv/bin/python tools/gen_fonts.py --unifont .staging/unifont-16.0.04.hex
# ③ 可靠的自查：解析 zh_font.h 的码点集合，比对 .ino / apps.cpp 里所有字符串字面量
```

### 8.6 改了 `include/` 或库，必须清构建缓存
`build/build.options.json` 里有绝对路径，项目目录移动后也必须清一次，否则报奇怪的错。

### 8.7 串口端口名每次插拔都会变
从 `usbmodem212101` 变成 `usbmodem1201` 就发生过一次。**每次先 `ls /dev/cu.usbmodem*`**，不要写死。
端口突然消失 = 设备掉线（拔了/线松了/hub 问题），`ioreg -p IOUSB` 里能看出有没有 Seeed 设备。

### 8.8 画圈判定的「延迟 + 残留」陷阱
`gSpinLastMs` 如果只要有倾斜就刷新，把设备斜着定住不动时窗口永不过期，累计角停在 2π 附近，
之后**任何一次无关抖动**都会把它顶过线 → 莫名触发旋风。
规则：①角度真在变才刷窗口 ②轨迹中断同时清零累计角 ③阈值留 1° 余量。

### 8.9 `enterSleep()` 会 `soundStop()`
要「入睡 + 摇篮曲」同时发生，顺序必须是 `enterSleep()` 在前、`soundPlay(SND_LULLABY)` 在后，反过来曲子会被掐掉。

### 8.10 同一拍里 `SEV_PET` 要优先于 `SEV_ROCK`
一次快抚必然也满足摇篮的单次间隔条件，所以分发时先判抚摸。

---

## 9. 想改 X，去看 Y

| 想改什么 | 去这里 |
|---|---|
| 手感/阈值/时长/颜色常量 | `config.h`（11 段，按功能分组，每段有注释） |
| 体感判定（新增一种动作） | `optional_sensors.cpp` 的 `sensorsUpdate()`，注意事件位只有 16 位，已用 11 位 |
| 角色反应（动作→动画） | `EmotionPlant.ino` 的 `appShake/appTap/appPet/appFlip/appLift/appSpin/appRock/appTripleTap` |
| 事件分发 | `EmotionPlant.ino` 里 `sensorsUpdate()` 之后那段 `if (sev & ...)`，约 3170 行 |
| 渲染/粒子/调色板 | `renderer.cpp`（`fxUpdate` 积分、`fxSetGravity` 重力场、`palApplyLook` 调色） |
| 音效 | `sound.cpp` 的 `SEQ_*` 音序表 + `soundPlay()` 分支（表在 ~110~175 行） |
| 台词 | `EmotionPlant.ino` 顶部的 `*_LINES[]` 表 + **记得补字库** |
| 识别词表 | `speech_recognizer.cpp:38` `KWS_WORDS[16]` + `tools/make_kws_templates.py` 重生成模板 |
| 情感词典 | `sentiment.cpp` 的 `EMOTION_WORDS[]` / `NEGATION_WORDS[]` / `DEGREE_WORDS[]` |
| 数值规则（成长/水/心情曲线） | `pet_state.cpp` + `config.h` 的成长段 |
| 番茄钟/闹钟/花园/家谱 | `apps.cpp`（含 Flash 页布局，见第 4 节） |
| 主界面布局 | `config.h` 的 `UI_*` 段 + `EmotionPlant.ino` 的 `appDrawHud()` |

---

## 10. 一次改动的标准验收流程

1. **改代码** → 编译，看体积余量（`Sketch uses ... (70%)`）。
2. **烧录**（端口先 ls）。烧录失败先查端口和进程占用，**不要复位**。
3. **写脚本验收**：`/tmp/xx.txt` + `tools/serial_capture.py`。优先用 `sim *` 注入，别让用户动手。
4. **读日志**：`grep -nE "\[SPIN\]|\[ROCK\]|\[STATUS" logs/xx.log`，确认事件触发**且不误触发**、帧率没掉。
5. **对照基线**：帧率应稳定 ~20.0 fps；改动前后对比 `commitUs/composeUs/sceneUs`。
6. **补文档**：README 加一章（功能/实现/实测日志三件套），本文件更新「已完成/待办」。

---

## 11. 用户偏好（会影响你被怎么评价）

- **写代码必须带中文注释**，关键步骤解释意图与参数。这是硬要求。
- 喜欢**可直接验证的命令、实测数值、串口日志**，不喜欢空泛描述。
- 倾向**在现有代码上增量修改**，不要重写。
- 回复用中文，**先给结论 + 实测摘要**，细节放后面。
- 这个项目是用户亲手带的作品（他本人是创客教育从业者），对美术观感和"手感"很在意；
  加功能时优先考虑「这个动作在真机上做起来舒不舒服」，而不是参数上能不能算出来。
