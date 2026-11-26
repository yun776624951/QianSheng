# 复盘证据：基线验证工具与原始输出

本目录保存 2026-11 复盘时使用的验证程序和原始运行日志，让文档中的每个测量结论都可以复现。
**这些文件不是产品代码**，也没有修改任何产品源文件：`qs_tests.cpp` 直接链接项目原有的
`src/dsp/*`、`src/app/config.cpp`、`src/app/platform.cpp` 和 RNNoise，用独立生成的信号与独立实现的音高估计器检验其行为。

| 文件 | 内容 |
|---|---|
| `qs_tests.cpp` | 验证程序（T1–T8） |
| `T1.log` | 恒等透明度与延迟（全部参数归零，比较输出与延迟对齐后的输入） |
| `T2.log` | 音高准确度：合成男声（已知逐采样 F0 真值），±4/7/12 半音，普通/低延迟模式 |
| `T3.log` | 嗓音测量（校准）准确度：合成男声、模拟笔记本麦克风（300 Hz 高通）、中英文 TTS |
| `T4.log` | 全部 26 个内置预设：CPU 实时系数、峰值、RMS、非有限值、输出 F0 中位数 |
| `T5.log` | 块大小不变性；声明块大小与实际块大小不一致时的降噪器行为 |
| `T6.log` | 单参数极端值注入（模拟导入恶意/损坏的预设文件） |
| `T7.log` | 配置/预设 JSON 类型错误时是否抛出未捕获异常 |
| `T8.log` | 抖动缓冲（DriftReader）2 小时长会话仿真 |

## 测试信号

- **合成男声**：加性合成（谐波 1/k 衰减 × 4 共振峰包络），基频 ~120 Hz，含滑音、颤音、/s/ 擦音、静音段和 -66 dBFS 底噪；逐采样记录 F0 真值。
- **TTS 语音**：Windows 自带 SAPI 语音（Microsoft Huihui 中文女声、Microsoft Zira 英文女声）在本机合成为 48 kHz 单声道 WAV，测试前统一归一化到 -9 dBFS 峰值，避免限幅器介入。
- **独立音高估计器**：归一化自相关（NACF，32 ms 窗，取不低于 0.9×最大值的最短周期 + 抛物线插值），与项目的 YIN 实现无共享代码。

## 复现步骤（Windows + VS 2022 Build Tools）

1. 在“x64 Native Tools Command Prompt for VS 2022”中进入本目录。
2. 用 SAPI 生成 `tts_zh.wav`、`tts_en.wav`（48 kHz/16 bit/单声道，可选；缺失时 T3/T4 中的 TTS 部分会报读文件失败）。
3. 编译（`SRC` 指向 `source` 目录；RNNoise 的 `denoise.c` 与项目的 `denoise.cpp` 同名，必须分开编译到不同目录）：

```bat
set SRC=..\..\..
mkdir rn
cl /nologo /c /O2 /W0 /D_USE_MATH_DEFINES /I%SRC%\third_party\rnnoise\include /Forn\ %SRC%\third_party\rnnoise\src\denoise.c %SRC%\third_party\rnnoise\src\rnn.c %SRC%\third_party\rnnoise\src\rnn_data.c %SRC%\third_party\rnnoise\src\pitch.c %SRC%\third_party\rnnoise\src\kiss_fft.c %SRC%\third_party\rnnoise\src\celt_lpc.c
cl /nologo /O2 /std:c++17 /EHsc /utf-8 /D_USE_MATH_DEFINES /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE /I%SRC% /I%SRC%\third_party\rnnoise\include qs_tests.cpp %SRC%\src\dsp\pitch_tracker.cpp %SRC%\src\dsp\voice_shifter.cpp %SRC%\src\dsp\effects.cpp %SRC%\src\dsp\denoise.cpp %SRC%\src\dsp\voice_engine.cpp %SRC%\src\dsp\presets.cpp %SRC%\src\app\config.cpp %SRC%\src\app\platform.cpp rn\*.obj /link shell32.lib comdlg32.lib advapi32.lib ole32.lib user32.lib
```

4. 运行 `qs_tests.exe`（全部）或 `qs_tests.exe T2`（单项）。全部测试在一台普通桌面机上约 1.5 分钟。

> 注意：T7 会在 exe 同目录临时写入并删除一个 `QianSheng.json`。

## 运行环境（本次）

Windows 11 Pro 10.0.26200，MSVC 19.44（VS 2022 Build Tools 17.14），Windows SDK 10.0.26100，Release /O2。
RTF（实时系数）数值与机器相关，只用于数量级比较。
