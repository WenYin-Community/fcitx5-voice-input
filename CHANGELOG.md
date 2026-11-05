# Changelog

## [0.6.5] - 2026-11-05

### Fixed
- 修复 PTT 按住说话无任何反应（不上字、无 preedit）：按下恢复采集后未开启
  投递门禁（`SetDeliveryEnabled`），音频帧全部被挡在 FrameQueue 之外，
  VAD worker 收不到帧。合并上游 capture delivery epoch 机制时遗漏

## [0.6.4] - 2026-11-05

### Fixed
- 修复 PTT 模式切换输入法时 fcitx5 崩溃（SIGSEGV）：`VADWorker::Start()`
  在直推模式下 `silero_` 为空，却仍调用 `silero_->Reset()`；合并上游时
  引入的空指针解引用

## [0.6.3] - 2026-11-05

### Fixed
- 修复 addon 在非构建发行版上无法加载（配置页空白）：onnxruntime 改为
  运行期 dlopen + `Ort::InitApi`，addon 不再有 `libonnxruntime.so.1` 的
  DT_NEEDED 与 `VERS_x.y.z` 符号版本需求
- 编译期固定 1.20 API 头文件，运行期兼容任意 `onnxruntime >= 1.20`

### Changed
- RPM 依赖改为 `onnxruntime >= 1.20`（只设下限，不锁版本）；CI 两个基线
  均使用 download 的 1.20 头文件

## [0.6.2] - 2026-11-05

### Changed
- `jsoncpp` 改为 vendored 静态编入（`third_party/jsoncpp` 1.9.6），消除发行版
  间 `libjsoncpp.so` 主版本差异（openSUSE `.so.27` / Fedora `.so.26`）
- RPM 依赖改为 soname `libpulse.so.0()(64bit)` + 包名 `onnxruntime`，均不锁版本
- DEB 依赖补充 t64 备选：`libpulse0 | libpulse0t64`、`libcurl4 | libcurl4t64`

## [0.6.1] - 2026-11-05

### Changed
- 打包改为通用 DEB/RPM：Debian 12 构建 DEB、openSUSE Tumbleweed 构建 RPM，
  产物不再带发行版标签
- 依赖按包名/soname 声明、不锁版本：修复 RPM 因 onnxruntime 的
  `libonnxruntime.so.1(VERS_x.y.z)` 符号节点导致的跨版本安装失败；DEB 改用
  `libcurl4 | libcurl4t64` 等通用包名
- CI 矩阵由 6 发行版收敛为 2 个基线；链接校验与单元测试并入 Debian 12 job

## [0.6.0] - 2026-10-01

### Added
- OpenAI 兼容 `chat` 模式支持小米 MiMo ASR（`mimo-v2.5-asr`）：新增 `EnableItn`
  开关（默认开；MiMo 的 `asr_options` 仅定义 `language`，建议关闭）

### Fixed
- 修复 `chat` 模式 `asr_options.language` 被整体覆盖、实际从未发送的问题；
  请求体构造抽至 `asr/utils/chat_asr_request` 并加单元测试
- 修复 Realtime 终态判定：按 `item_id` 追踪在途 item，`error` 不再导致 30s
  兜底等待（#44）
- 修复保序闸门单段卡死阻塞后续所有语音段：新增停滞放行（#43）
- 修复 WS 发送与 End 路径无界阻塞：在发送预算与 End 预算内收敛，上游不读
  socket 时不再拖住会话回收（#42）
- 修复跨 TCP 分片的 WS 事件消息丢弃已收前缀（#41）

### Changed
- CI 新增 `tests` job：在具备 WebSocket 的容器中真实执行协议级用例；
  `BUILD_TESTS` 使用说明同步
- 文档：入门/安装/配置/排障指南（#40）、产品 PRD 现状基线、测试现状、流式
  后端运行排查；小米 MiMo 配置融合进 Chat 模式文档（#50）

### Merged（本仓库）
- 同步上游 v0.6.0，保留本仓库的按住说话（PTT）模式、状态栏音量电平条与
  单元测试；AUR 构建跟随上游移出仓库，由 AUR 外部单独维护

## [0.4.2] - 2026-09-29

### Fixed
- **按住说话（PTT）热键完全不工作**：松开事件按 key code 匹配，而修饰键的
  code 未必在松开时保留（部分前端给 0），导致松开分支被跳过——录音停不下来、
  状态一直停在「录音中」。改为按 keysym 匹配，并用 `isReleaseOfModifier`
  兜底修饰键的合成释放形态
- **松开一次后再按热键无任何反应**：`Pipeline::Start()` 在流水线运行中直接返回，
  而 PTT 松开恰恰只停采集、流水线仍在运行，于是采集再也不会重启
- **PTT 实际仍在走 Silero 分段**：`SetDirectPush()` 从未被生产代码调用；同时
  直推路径用「帧队列空闲」判断结束，而 32ms 帧间隔下每 2ms 轮询必然看到空闲，
  每段语音在第一帧后就被截断。现在模式由 Init 与配置热加载统一设置，
  结束改为松手后的显式请求
- **首次按下热键响应慢**：此前到按下才创建线程、加载 ONNX 模型、打开音频设备。
  新增 `Prepare()`，切换输入法时即预启动线程与引擎，按下只需开采集
- 引擎未配置时按热键无任何反馈（状态栏仍显示录音中），现在明确提示
- 松开后状态被 VAD 的 End 回调覆盖为「就绪」，现保持「识别中」直到结果返回
- `StopCapture()` 先请求收尾再停采集，会让 worker 在采集仍在产帧时提前收尾、
  丢掉尾音；改为先停采集（join）再请求收尾

### Changed
- `Pipeline::Start()` 返回 `bool`，失败可被调用方感知
- 移除 `pttHeldKeyCode_`（匹配改为 keysym 后成为只写不读的死状态）

## [0.4.1] - 2026-08-12

### Changed
- CI 重构：7 发行版容器矩阵构建（Ubuntu 24.04/26.04、Debian 12/13、Fedora 44、
  openSUSE Tumbleweed、Arch），产出 DEB/RPM/pkg.tar.zst 原生包（#22）
- onnxruntime 双策略：发行版系统包优先（DEB 开 dpkg-shlibdeps 自动依赖、
  RPM 由 rpmbuild 自动生成），无系统包的发行版下载 upstream release（1.28.0）
- AUR 构建去除 Docker daemon（archlinux 容器内 makepkg）
- release 改用 softprops/action-gh-release v3 创建 draft release

### Fixed
- 修复 curl >= 8.2.0 的 `curl_ws_recv` metap 参数 const 化导致的编译失败
  （Debian 12 curl 7.88 等老版本，按 LIBCURL_VERSION_NUM 条件分支）

### Added（本仓库）
- 小米 MiMo ASR：复用 OpenAI 兼容引擎，强制 chat 格式 + api-key 认证
- 按住说话（PTT）模式：按住热键录音，松开上屏，热键可配置
- 录音时状态栏音量电平条（10 格，200ms 刷新）
- 单元测试套件（`tests/`，CI 各发行版构建内跑 ctest）
- 配置界面后端选项按「协议/模式（典型提供商）」标注，API 模式写清传输方式
- AUR 构建配方（`aur/PKGBUILD`）与独立 RPM spec（`rpm/`），随 release 发布

### Fixed（本仓库）
- VAD 起始帧被重复送入 ASR，导致每段语音开头多出 32ms 音频
- PulseAudio 读取可能卡死时不再 join，避免退出流程冻结
- 队列加上容量上界，防止异常路径下内存无界增长
- 配置热加载竞态；PTT 短语音被静音阈值误丢弃
- PTT 结果重复上屏、热键二次按下失效
- 打包元数据：PKGBUILD 许可证与模型来源、RPM spec 版本与文件清单、
  DEB/RPM 的 URL 与描述均修正为指向本仓库

## [0.4.0] - 2026-08-11

### Added
- OpenAI GPT-Realtime 流式实时转录（#10/#11）
- 输入法图标 SVG + 多尺寸 PNG（#13）
- 录音后端可选依赖：PipeWire/PulseAudio 任一缺失时仅失去对应后端，addon 仍可构建（#19）
- 录音库运行期 dlopen 延迟加载：无链接期 DT_NEEDED 依赖，库升级/soname 变更不影响已安装 addon（#19）
- DEB 包补齐 Depends/Recommends 依赖声明；CI 新增 build-no-pipewire 降级构建验证（#19）

### Fixed
- 修复会话线程 UAF 与多处数据竞争（#14/#15）
- 日志降级、配置权限、停止路径与资源上限加固（#14/#16）
- Realtime 引擎周期 commit 失效 / End 尾部音频丢失 / preedit 回退（#12）
- 修复 PulseAudio Stop 跨线程 `pa_simple_free` 导致的 `free(): invalid pointer` 崩溃（#17）
- 修复 classicui 不显示图标问题（#13）

## [0.3.1] - 2026-07-14

### Changed
- 构建/安装脚本移至 `scripts/`

## [0.3.0] - 2026-07-13

### Added
- 输入法图标：SVG 矢量图标 + 多尺寸 PNG（16/22/24/32/48）
- `voiceinput.conf` 输入法注册配置文件
- 输入法注册采用 `OnDemand=True` conf 模式，对齐 fcitx5 官方做法

### Fixed
- 修复 classicui 不显示图标问题（仅 SVG 不被 GTK 图标主题识别）
- 修复 conf + C++ `listInputMethods()` 双重注册冲突
- 清理无意义的假多语言占位

## [0.2.0] - 2026-06-30

### Added
- 火山引擎 WebSocket ASR 支持
- LLM 后处理客户端（文本润色）
- ASR Session Reaper（会话回收机制）

## [0.1.5] - 2026-06-15

### Added
- PulseAudio 音频捕获后端
- Silero VAD 集成
- 管道编排（FrameQueue → VADWorker → UtteranceQueue → ASRWorker）

## [0.1.0] - 2026-06-01

### Added
- 初始版本：OpenAI 兼容 API ASR
- PipeWire 音频捕获
- Fcitx5 InputMethodEngineV2 集成
