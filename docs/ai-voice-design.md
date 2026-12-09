# AI 声线：本地训练 + 实时变声 设计说明（v1）

> 状态：实施中（dev/1.1.0）。本文件同时是实现约定：Python 端（`ai/`）与 C++ 端（`src/app/ai_*`）都以这里的接口为准。

## 1. 目标与边界

- 用户把一个文件夹的**目标声音**录音（建议 10–30 分钟、干净的单人说话或清唱）交给千声，在**本机 NVIDIA GPU**上训练 RVC v2（48 kHz）模型，然后在千声里**实时**使用这个声线。
- 目标硬件：作者的 RTX 4090 Laptop（16 GB）。其他 NVIDIA GPU 能用即可，不做专门优化；没有 CUDA 时允许 CPU 回退（很慢，界面明确提示）。
- 默认实时延迟目标：由音频块、输出余量、推理耗时和算法延迟共同决定，不是单个块长。当前默认块 300 ms；2026-11-28 本机 RTX 4090 测试模型报告 546.3 ms（不含声卡和聊天软件缓冲）。100–130 ms 块仅在推理吞吐满足时可选。原有 DSP 变声模式完全保留，AI 模式是可选的另一条声音路径。
- 不做：云端训练、模型市场、从网上自动下载声线；不提供“克隆某个人”的引导或预设。

## 2. 技术选型

| 部分 | 选择 | 理由 |
|---|---|---|
| 模型 | RVC v2，48k，带 F0（`SynthesizerTrnMs768NSFsid`） | 事实标准；与 Applio/w-okada 模型互通；千声内部就是 48 kHz，输出无需重采样 |
| 训练/推理代码 | 原样引入 RVC 官方仓库 v2.3（MIT，提交 `81eed5e8f68b6bed1789f682fe78cdd324495afc`，2026-08-04）需要的文件到 `ai/rvc/`；改动全部记录在 `ai/rvc/QIANSHENG_CHANGES.txt` | 经过大量用户验证的训练配方；避免自写训练代码带来的质量风险 |
| 运行环境 | 独立 venv：torch 2.7.1+cu128、torchaudio 2.7.1、numpy<2、librosa 0.10、transformers 4.49、faiss-cpu、av、scikit-learn（与 RVC 2.3 验证过的组合一致） | `ai/setup_env.ps1` 一键安装并校验权重哈希 |
| 预训练权重 | 官方 Hugging Face `lj1995/VoiceConversionWebUI`：`hubert_base/`（HF 格式）、`rmvpe.pt`、`pretrained_v2/f0G48k.pth`、`f0D48k.pth` | 安装脚本逐个校验 SHA-256 / git blob SHA-1 |
| 实时通信 | 共享内存 + 两个命名事件（请求/应答），协议改编自 RVC 官方 `RVCRealtimeVST`（MIT） | 进程隔离：Python 崩溃不影响千声；音频线程不等待 IPC |

## 3. 目录约定

`AIRoot` 的解析顺序：环境变量 `QIANSHENG_AI_ROOT` → 千声设置 `ai.root` → `%LOCALAPPDATA%\QianSheng\ai` → `%USERPROFILE%\QianSheng-AI`（取第一个存在 `env\Scripts\python.exe` 的；都不存在时安装到 `%LOCALAPPDATA%\QianSheng\ai`）。路径必须是纯 ASCII。

```
AIRoot/
  env/                      Python venv（setup_env.ps1 创建）
  assets/hubert_base/ assets/rmvpe/rmvpe.pt assets/pretrained_v2/f0G48k.pth f0D48k.pth   （与 RVC 2.3 的 assets 布局一致）
  models/<声线名>/model.pth          RVC 小模型（推理用）
                 /model.index        faiss 检索索引（added_*.index 改名）
                 /qs_model.json      千声元数据（见 §5）
  work/<声线名>/                     训练中间文件（RVC 的 logs/EXPERIMENT），训练成功后可清理
  logs/                              训练与 worker 日志
  env_info.json                      setup_env.ps1 写入的环境报告
```

程序侧：`ai/`（Python 包与 RVC 代码）随 exe 一起发布在 `QianSheng.exe` 同级目录；CMake 构建后把源码树的 `ai/` 复制到 exe 旁边。

## 4. Python 端（`ai/`）

- `ai/rvc/`：RVC v2.3 原样文件（`infer/`、`train/`、`configs/`、`tools/` 中训练与推理所需部分 + `LICENSE`）。允许的修改只有：资源/工作目录改为读取环境变量 `QS_AI_ASSETS`、`QS_AI_WORK`；去掉 WebUI/gradio/i18n 依赖；在训练循环中输出进度行。
- `ai/qs_ai/` 千声自己的代码：
  - `python -m qs_ai.doctor` → 打印一行 `QS_DOCTOR {json}`：python/torch/cuda/gpu/vram、各权重是否存在且哈希正确、可用空间。
  - `python -m qs_ai.train --data <目录> --name <声线名> --consent [--epochs N] [--batch N] [--sr 48k]`：
    阶段 `scan → prepare → preprocess → f0 → features → filelist → train → index → package`。
    每个阶段输出 `QS_TRAIN {"stage":..., "status":"running|ok|error", "progress":0..1, "epoch":k, "total_epochs":n, "eta_s":s, "message":"..."}`。
    规则：总有效时长 < 60 s 拒绝；< 5 min 警告；默认轮数按时长：<5 min 300，5–15 min 250，15–30 min 200，>30 min 150；批大小按显存自动（16 GB → 8）。没有 `--consent` 直接退出（返回码 2）。
    取消：调用方结束进程树；下次以同名开始时清理 `work/<名>`。
  - `python -m qs_ai.worker --map <name> --request <name> --response <name> --config <json> --parent-pid <pid>`：实时推理 worker（协议见 §6）；父进程消失或 3 秒收不到请求心跳时自行退出。
  - `python -m qs_ai.infer_file --model <模型目录> --input <wav> --output <wav> [--pitch N] [--index-rate r]`：离线转换（测试与“试听”用）。
- 安全：所有 `.pth` 只用 `torch.load(..., weights_only=True)` 加载（torch 2.7 默认如此），失败即拒绝该模型并给出原因。

## 5. 模型元数据 `qs_model.json`

```json
{
  "format": 1, "name": "示例声线", "created": "2026-11-26T18:00:00+08:00",
  "sample_rate": 48000, "rvc_version": "v2", "f0": true,
  "dataset_seconds": 742.5, "epochs": 250, "batch_size": 8,
  "median_f0": 212.4, "f0_p10": 168.0, "f0_p90": 281.0,
  "consent": { "attested": true, "text": "我确认……", "time": "2026-11-26T17:58:00+08:00" },
  "source": "trained",          // trained | imported
  "qs_ai_version": "1.0"
}
```

`median_f0` 由训练集 RMVPE F0 计算，用于“自动音高”：`pitch = 12·log2(median_f0 / 用户嗓音测量值)`，与千声现有性别预设的“目标音高”逻辑一致。

## 6. 实时协议（共享内存 v1）

- 映射名 `Local\QianShengAI_<pid>_<n>_map`，事件 `..._request` / `..._response`（自动复位）。映射大小 = 4096 字节头 + 2 × 131072 个 float32（输入区、输出区）。
- 头部（小端，偏移/类型）：
  `0 u32 magic 0x49415351('QSAI')`，`4 u32 version=1`，`8 i32 state`（1 启动、2 加载、3 就绪、-1 错误、-2 请求停止），`12 u32 request_seq`，`16 u32 response_seq`，`20 u32 frames`，`24 u32 sample_rate(48000)`，
  `32 f32 pitch_semitones`，`36 f32 formant_semitones`，`40 f32 index_rate`，`44 f32 rms_mix`，`48 f32 gate_db`，`56 f32 infer_ms`（worker 写），`64 u32 f0_method`（0 rmvpe，1 fcpe，2 pm），`68 u32 host_pid`，`128..639 status_text`（UTF-8，0 结尾）。
- 一次请求 = 一个块（`frames` = 块长，10 ms 的整数倍，48 kHz）。C++ 客户端线程写输入区 + 参数 + `request_seq`，置请求事件，等应答事件；worker 处理后写输出区、`infer_ms`、`response_seq`，置应答事件。
- worker 内部算法与 RVC `realtime_gui`/VST worker 相同：滑动输入窗（extra + crossfade + sola + block）、16 kHz 重采样、HuBERT 特征、RMVPE F0（带缓存）、可选 faiss 检索混合、`net_g.infer(skip_head, return_length)`、SOLA 对齐 + 正弦平方交叉淡化。

## 7. C++ 端

- `src/app/ai_bridge.h/.cpp`（改编自 RVCRealtimeVST `WorkerClient`，MIT）：
  - 音频线程只调用 `pushInput()` / `popOutput()`（无锁 SPSC，绝不阻塞）；独立客户端线程负责启动 worker、交换数据块、超时与错误处理。
  - worker 进程放入 Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`），千声退出或崩溃时 worker 一定被结束；`CREATE_NO_WINDOW`；stdout/stderr 写到 `AIRoot/logs/worker-*.log`。
  - 状态：Off / Starting / Loading / Ready / Error（+ 文本）、推理耗时、额外延迟、丢块数。
- `VoiceEngine` 增加“外部声音源”接口：启用且就绪时，用外部输出替代 PSOLA 输出，后续的均衡/效果/压缩/自动音量/限幅照常；原声（dry）延迟线按外部延迟对齐。
- **隐私原则**：AI 模式开启但 worker 未就绪、出错或欠载时，输出**静音**，绝不把用户原声送给对方；界面明确显示“AI 声线加载中，对方暂时听不到你”。
- 新页签“AI 声线”：环境（安装/检查）、我的声线（列表、使用、删除、打开文件夹、导入 RVC 模型）、训练新声线（选文件夹、名称、训练强度、**授权确认**、进度/ETA/日志、停止）、实时参数（自动/手动音高、共振峰、检索强度、块大小/延迟、状态）。
- 设置 `ai`：`root, enabled, model, pitchAuto, pitch, formant, indexRate, rmsMix, blockMs, crossfadeMs, extraMs, f0Method`。

## 8. 授权与合规

- 训练前必须勾选：“我确认这些录音是我本人的声音，或我已获得声音主人的明确授权；我不会用它冒充他人或进行欺诈。”勾选内容与时间写入 `qs_model.json`。
- 导入外部 RVC 模型时需要同样的确认。
- 界面与 README 写明：AI 声线只用于娱乐、创作与隐私保护；不得冒充真实人物。

## 9. 验收

| 项目 | 标准 |
|---|---|
| 环境 | `setup_env.ps1` 在本机成功；`qs_ai.doctor` 报告 CUDA 可用、全部权重哈希正确 |
| 训练 | 用合成/TTS 数据集（约 6–8 分钟）在 4090 Laptop 上完整跑通全部阶段，生成模型包与元数据；中途取消不留下损坏的模型包 |
| 离线转换 | 输出全部有限值、时长与输入一致；音高跟随（设定 0 半音时输出 F0 中位数与输入相差 ≤ 1 半音） |
| 实时 worker | 当前默认 300 ms 块下推理耗时 p95 < 块长的 80%；连续 10 分钟零超时；worker 异常后的首个音频回调必须全零 |
| C++ 集成 | 假 worker（回声）与真 worker 均可用；worker 崩溃/卡住 → 状态 Error、输出静音、千声不卡死；退出千声后无残留 python 进程 |
