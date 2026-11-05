#include <cassert>
#include <string>
#include <sys/stat.h>

#include <fcitx-config/iniparser.h>
#include <fcitx-utils/eventdispatcher.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/i18n.h>
#include <fcitx-utils/log.h>
// Ubuntu 24.04 等旧发行版的 fcitx5 仅有弃用的 standardpath.h，
// 新版（fcitx5 >= 5.1.x）提供 standardpaths.h，条件编译兼容两者
#if __has_include(<fcitx-utils/standardpaths.h>)
#include <fcitx-utils/standardpaths.h>
#define VOICE_INPUT_HAS_STANDARDPATHS
#else
#include <fcitx-utils/standardpath.h>
#endif
#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputpanel.h>
#include <fcitx/text.h>
#include <fcitx/instance.h>
#include <fcitx/userinterface.h>

#include "engine.h"

#include "asr/openai_asr.h"
#include "asr/realtime_asr.h"
#include "asr/mistral_asr.h"
#include "asr/volcengine_asr.h"
#include "llm/llm_client.h"

namespace fcitx {

namespace {

// 配置文件可能含 API Key 等敏感凭据，保存后收紧为仅所有者可读写
void RestrictConfigFilePermissions(const std::string& relativePath) {
#ifdef VOICE_INPUT_HAS_STANDARDPATHS
    auto configDir = StandardPaths::global().userDirectory(StandardPathsType::Config);
    std::string fullPath = (configDir / relativePath).string();
#else
    auto configDir = StandardPath::global().userDirectory(StandardPath::Type::Config);
    std::string fullPath = configDir + "/" + relativePath;
#endif
    if (::chmod(fullPath.c_str(), S_IRUSR | S_IWUSR) != 0) {
        FCITX_WARN() << "[voice-input] Failed to set 0600 permissions on "
                     << fullPath;
    }
}

// 端点走明文协议且非本机回环时，API Key 将明文传输，给出醒目警告
bool EndpointUsesPlaintext(const std::string& endpoint) {
    if (endpoint.empty()) return false;
    if (endpoint.rfind("https://", 0) == 0 || endpoint.rfind("wss://", 0) == 0)
        return false;
    if (endpoint.rfind("http://", 0) == 0 || endpoint.rfind("ws://", 0) == 0) {
        if (endpoint.find("localhost") != std::string::npos ||
            endpoint.find("127.0.0.1") != std::string::npos ||
            endpoint.find("[::1]") != std::string::npos)
            return false;
        return true;
    }
    return false;
}

} // namespace

VoiceInputEngine::VoiceInputEngine(Instance* instance)
    : instance_(instance), pipeline_(std::make_unique<Pipeline>()) {
    fcitx::registerDomain(FCITX_GETTEXT_DOMAIN, VOICE_INPUT_LOCALE_DIR);
    eventDispatcher_.attach(&instance_->eventLoop());
    reloadConfig();
    // Core calls deactivate with the original FocusOut/SwitchInputMethod event
    // (fcitx5 5.1.22 instance.cpp), not its later notification event.
    eventWatchers_.push_back(instance_->watchEvent(
        EventType::InputContextDestroyed, EventWatcherPhase::PreInputMethod,
        [this](Event& event) {
            auto& contextEvent = static_cast<InputContextEvent&>(event);
            if (activeIc_.get() == contextEvent.inputContext()) {
                pendingPreeditText_.clear();
                DeactivateContext(true);
            }
        }));
    eventWatchers_.push_back(instance_->watchEvent(
        EventType::InputContextSwitchInputMethod, EventWatcherPhase::PostInputMethod,
        [this](Event& event) {
            auto& switched = static_cast<InputContextSwitchInputMethodEvent&>(event);
            // Core skips engine callbacks for unfocused contexts. This also
            // catches an explicit tray/remote switch after opening the mixer.
            // Other contexts' non-voice switches do not own this capture stream.
            if (switched.oldInputMethod() == "voiceinput" &&
                captureOwnerIc_.get() == switched.inputContext() &&
                instance_->inputMethod(switched.inputContext()) != "voiceinput") {
                DeactivateContext(false);
            }
        }));
    eventWatchers_.push_back(instance_->watchEvent(
        EventType::InputMethodGroupAboutToChange, EventWatcherPhase::PostInputMethod,
        [this](Event&) {
            if (initialized_) DeactivateContext(false);
        }));
}

VoiceInputEngine::~VoiceInputEngine() {
    eventWatchers_.clear();
    pipeline_->Abort();
    eventDispatcher_.detach();
}

void VoiceInputEngine::reloadConfig() {
    readAsIni(config_, "conf/voiceinput.conf");
    readAsIni(openaiConfig_, "conf/voiceinput-openai.conf");
    readAsIni(volcengineConfig_, "conf/voiceinput-volcengine.conf");
    readAsIni(mistralConfig_, "conf/voiceinput-mistral.conf");
    FCITX_INFO() << "[voice-input] reloadConfig: backend="
                 << *config_.activeBackend;
}

void VoiceInputEngine::setConfig(const RawConfig& rawConfig) {
    config_.load(rawConfig, true);
    FCITX_INFO() << "[voice-input] setConfig: backend="
                 << *config_.activeBackend;

    bool saved = safeSaveAsIni(config_, "conf/voiceinput.conf");
    RestrictConfigFilePermissions("conf/voiceinput.conf");
    FCITX_INFO() << "[voice-input] setConfig saved=" << saved;

    if (initialized_) {
        pipeline_->SetConfig(config_);
        ReloadActiveAsrClient();
    }
}

const Configuration* VoiceInputEngine::getSubConfig(
    const std::string& path) const {
    FCITX_INFO() << "[voice-input] getSubConfig: path=" << path;
    if (path == "asr/openai") {
        return &openaiConfig_;
    }
    if (path == "asr/volcengine") {
        return &volcengineConfig_;
    }
    if (path == "asr/mistral") {
        return &mistralConfig_;
    }
    FCITX_WARN() << "[voice-input] getSubConfig: unknown path=" << path;
    return nullptr;
}

void VoiceInputEngine::setSubConfig(const std::string& path,
                                    const RawConfig& rawConfig) {
    FCITX_INFO() << "[voice-input] setSubConfig: path=" << path;
    if (path == "asr/openai") {
        openaiConfig_.load(rawConfig, true);
        safeSaveAsIni(openaiConfig_, "conf/voiceinput-openai.conf");
        RestrictConfigFilePermissions("conf/voiceinput-openai.conf");
        FCITX_INFO() << "[voice-input] Saved openai sub-config";
    } else if (path == "asr/volcengine") {
        volcengineConfig_.load(rawConfig, true);
        safeSaveAsIni(volcengineConfig_, "conf/voiceinput-volcengine.conf");
        RestrictConfigFilePermissions("conf/voiceinput-volcengine.conf");
        FCITX_INFO() << "[voice-input] Saved volcengine sub-config";
    } else if (path == "asr/mistral") {
        mistralConfig_.load(rawConfig, true);
        safeSaveAsIni(mistralConfig_, "conf/voiceinput-mistral.conf");
        RestrictConfigFilePermissions("conf/voiceinput-mistral.conf");
        FCITX_INFO() << "[voice-input] Saved mistral sub-config";
    }

    if (initialized_) {
        ReloadActiveAsrClient();
    }
}

void VoiceInputEngine::activate(const InputMethodEntry& entry,
                                InputContextEvent& event) {
    FCITX_UNUSED(entry);
    FCITX_UNUSED(event);
    InitializeIfNeeded();
    activeIc_ = event.inputContext()->watch();
    captureOwnerIc_ = event.inputContext()->watch();
    pendingPreeditText_.clear();
    pendingPreeditUtteranceId_ = 0;
    uint64_t generation = activeGeneration_.fetch_add(1) + 1;
    sessionGeneration_.store(generation);

    pipeline_->SetGeneration(generation);

    bool wasRunning = pipeline_->IsRunning();
    bool isPTT = (config_.voiceInputMode.value() == "ptt");

    // PTT 模式在此先把 VAD/ASR 线程拉起来但不采集，按下热键时只需开采集，
    // 避免现场等待线程创建与音频设备打开（表现为「按下后要等一会儿才响应」）
    bool ready = true;
    if (!wasRunning) {
        ready = isPTT ? pipeline_->Prepare() : pipeline_->Start();
    }

    FCITX_INFO() << "[voice-input] Activate: gen=" << generation
                 << " wasRunning=" << wasRunning
                 << " ptt=" << isPTT
                 << " ready=" << ready
                 << " ic=" << (activeIc_.get() != nullptr);

    statusText_.clear();
    // 引擎/采集未就绪时必须如实告知，否则按热键毫无反应且界面仍显示就绪
    if (!ready) {
        SetStatus(_("语音识别未配置"));
    } else if (isPTT) {
        SetStatus(_("按住热键说话"));
    } else {
        SetStatus(_("语音输入就绪"));
    }
}

void VoiceInputEngine::deactivate(const InputMethodEntry& entry,
                                  InputContextEvent& event) {
    FCITX_UNUSED(entry);
    if (captureOwnerIc_.get() != event.inputContext()) return;
    DeactivateContext(event.type() == EventType::InputContextFocusOut);
}

void VoiceInputEngine::DeactivateContext(bool keepCapture) {
    uint64_t generation = activeGeneration_.fetch_add(1) + 1;
    sessionGeneration_.store(0);

    FCITX_INFO() << "[voice-input] Deactivate: gen=" << generation
                 << " keepCapture=" << keepCapture;

    pttActive_ = false;
    awaitingResult_ = false;
    pttDelayedStopEvent_.reset();
    recording_.store(false);
    ClearUI();
    activeIc_.unwatch();

    if (keepCapture) {
        pipeline_->Pause();
    } else {
        pipeline_->Stop();
        captureOwnerIc_.unwatch();
    }
}

std::vector<InputMethodEntry> VoiceInputEngine::listInputMethods() {
    std::vector<InputMethodEntry> entries;
    entries.emplace_back("voiceinput", _("Voice Input"), "zh_CN",
                         "voiceinput");
    entries.back().setConfigurable(true);
    return entries;
}

void VoiceInputEngine::keyEvent(const InputMethodEntry& entry,
                                KeyEvent& keyEvent) {
    FCITX_UNUSED(entry);

    // Commit pending preedit on any key press
    auto* ic = activeIc_.get();
    if (!pendingPreeditText_.empty() && ic && ic == keyEvent.inputContext() &&
        !keyEvent.isRelease()) {
        ic->commitString(pendingPreeditText_);
        ic->inputPanel().reset();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
        SetStatus(_("语音输入就绪"));
        pendingPreeditText_.clear();
        pendingPreeditUtteranceId_ = 0;
        FCITX_DEBUG() << "[voice-input] Preedit committed on keyEvent";
    }

    // Push-to-talk hotkey handling
    if (config_.voiceInputMode.value() != "ptt") return;
    assert(pipeline_);

    const auto& hotkeys = config_.pttHotkey.value();
    bool isPTTKey = false;
    for (const auto& k : hotkeys) {
        if (keyEvent.rawKey().sym() == k.sym()) {
            isPTTKey = true;
            break;
        }
    }
    if (!isPTTKey) return;

    if (keyEvent.isRelease()) {
        // 匹配松开事件时要看符号，不能看 key code：修饰键的 code 由前端提供，
        // 按下与松开的 code 未必一致（部分前端给 0），用 code 比较会漏掉松开，
        // 表现就是「松开后仍显示录音中」。
        bool isHeld = false;
        for (const auto& k : hotkeys) {
            if (keyEvent.rawKey().isReleaseOfModifier(k) ||
                keyEvent.rawKey().sym() == k.sym()) {
                isHeld = true;
                break;
            }
        }
        if (!isHeld) return;
        if (pttActive_) {
            pttActive_ = false;
            // 立即复位电平显示，状态交由「识别中…」接管
            recording_.store(false);
            // 延迟停采集：留住松开瞬间的尾音
            uint64_t gen = sessionGeneration_.load();
            pttDelayedStopEvent_ = instance_->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 200000, 0,
                [this, gen](EventSourceTime*, uint64_t) {
                    if (pttActive_) return true;  // cancelled by new press
                    pipeline_->StopCapture();
                    FCITX_INFO() << "[voice-input] PTT delayed stop";
                    return true;
                });
            pttDelayedStopEvent_->setOneShot();
            awaitingResult_ = true;
            SetStatus(_("识别中..."));
            FCITX_INFO() << "[voice-input] PTT released";
        }
    } else if (!keyEvent.isRelease()) {
        // 取消尚未触发的延迟停止，使快速连按不会打断本次录音
        if (pttDelayedStopEvent_) {
            pttDelayedStopEvent_.reset();
        }
        if (!pttActive_) {
            // Start() 在流水线仍运行时走「恢复采集」分支，不会重建线程；
            // 若上次松开后已延迟停止过，则此处会完整重启
            if (!pipeline_->Start()) {
                // 未配置 ASR 引擎或采集打不开：不要谎报「录音中」
                SetStatus(_("语音识别未配置"));
                FCITX_WARN() << "[voice-input] PTT pressed but pipeline not ready";
                return;
            }
            pttActive_ = true;
            awaitingResult_ = false;
            recording_.store(true);
            SetStatus(_("录音中..."));
            FCITX_INFO() << "[voice-input] PTT pressed";
        }
    }
}

void VoiceInputEngine::OnAsrResult(const std::string& text) {
    uint64_t generation = sessionGeneration_.load();
    // 语音转写内容属敏感个人信息，仅记录长度而非内容
    FCITX_DEBUG() << "[voice-input] OnAsrResult: len=" << text.size()
                  << " sessionGen=" << generation
                  << " activeGen=" << activeGeneration_.load();
    eventDispatcher_.schedule([this, generation]() {
        if (generation == 0 || activeGeneration_.load() != generation) {
            FCITX_INFO() << "[voice-input] PollResults skipped: gen="
                         << generation << " active=" << activeGeneration_.load();
            return;
        }
        PollResults();
    });
}

void VoiceInputEngine::SetStatus(const std::string& text) {
    uint64_t generation = activeGeneration_.load();
    auto context = activeIc_;
    eventDispatcher_.schedule([this, text, generation, context]() {
        if (activeGeneration_.load() != generation) return;
        statusText_ = text;
        if (auto* ic = context.get()) {
            ic->updateUserInterface(UserInterfaceComponent::StatusArea);
        }
    });
}

void VoiceInputEngine::ClearUI() {
    // deactivate already runs on the main thread. Finish the old context now:
    // deferring this until dispatch can commit its preedit to a new context.
    statusText_.clear();
    if (auto* ic = activeIc_.get()) {
        if (!pendingPreeditText_.empty()) {
            ic->commitString(pendingPreeditText_);
        }
        ic->inputPanel().reset();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
        ic->updateUserInterface(UserInterfaceComponent::StatusArea);
    }
    pendingPreeditText_.clear();
    pendingPreeditUtteranceId_ = 0;
}

std::string VoiceInputEngine::subModeLabelImpl(const InputMethodEntry& entry,
                                                InputContext& ic) {
    FCITX_UNUSED(entry);
    if (&ic == activeIc_.get() && !statusText_.empty()) {
        return statusText_;
    }
    return {};
}

std::unique_ptr<AsrEngine> VoiceInputEngine::CreateAsrEngine() {
    auto backend = *config_.activeBackend;
    FCITX_INFO() << "[voice-input] CreateAsrEngine: backend=" << backend;
    auto asrConfig = AsrEngine::Config{};
    std::unique_ptr<AsrEngine> asr;

    if (backend == "volcengine") {
        asrConfig.apiEndpoint = *volcengineConfig_.endpoint;
        if (EndpointUsesPlaintext(asrConfig.apiEndpoint)) {
            FCITX_WARN() << "[voice-input] Volcengine endpoint is not TLS, "
                         << "API credentials will be sent in plaintext: "
                         << asrConfig.apiEndpoint;
        }
        asrConfig.apiKey = *volcengineConfig_.apiKey;
        asrConfig.authMode = *volcengineConfig_.authMode;
        asrConfig.appKey = *volcengineConfig_.appKey;
        asrConfig.accessKey = *volcengineConfig_.accessKey;
        asrConfig.resourceId = *volcengineConfig_.resourceId;
        asrConfig.modelName = "bigmodel";
        asrConfig.chunkMs = *volcengineConfig_.chunkMs;
        asrConfig.enableItN = *volcengineConfig_.enableITN;
        asrConfig.enablePunc = *volcengineConfig_.enablePunc;
        asrConfig.enableDdc = *volcengineConfig_.enableDDC;
        asrConfig.enableNonstream = *volcengineConfig_.enableNonstream;
        asrConfig.endWindowMs = *volcengineConfig_.endWindowMs;
        FCITX_INFO() << "[voice-input] Volcengine config: endpoint="
                     << asrConfig.apiEndpoint
                     << " apiKey=" << (asrConfig.apiKey.empty() ? "(empty)" : "***");
        asr = std::make_unique<VolcengineAsrEngine>();
    } else if (backend == "mistral") {
        asrConfig.apiEndpoint = *mistralConfig_.baseUrl;
        if (EndpointUsesPlaintext(asrConfig.apiEndpoint)) {
            FCITX_WARN() << "[voice-input] Mistral endpoint is not TLS, "
                         << "API credentials will be sent in plaintext: "
                         << asrConfig.apiEndpoint;
        }
        asrConfig.apiKey = *mistralConfig_.apiKey;
        asrConfig.modelName = *mistralConfig_.model;
        asrConfig.commitIntervalMs = *mistralConfig_.commitIntervalMs;
        asrConfig.targetStreamingDelayMs = *mistralConfig_.targetStreamingDelayMs;
        FCITX_INFO() << "[voice-input] Mistral config: endpoint="
                     << asrConfig.apiEndpoint
                     << " model=" << asrConfig.modelName
                     << " delay=" << asrConfig.targetStreamingDelayMs;
        asr = std::make_unique<MistralAsrEngine>();
    } else {
        asrConfig.apiEndpoint = *openaiConfig_.baseUrl;
        if (EndpointUsesPlaintext(asrConfig.apiEndpoint)) {
            FCITX_WARN() << "[voice-input] OpenAI endpoint is not TLS, "
                         << "API credentials will be sent in plaintext: "
                         << asrConfig.apiEndpoint;
        }
        asrConfig.apiKey = *openaiConfig_.apiKey;
        asrConfig.modelName = *openaiConfig_.model;
        asrConfig.apiMode = *openaiConfig_.apiMode;
        asrConfig.enableItn = *openaiConfig_.enableItn;
        asrConfig.commitIntervalMs = *openaiConfig_.commitIntervalMs;
        auto language = *openaiConfig_.language;
        if (language == "auto") {
            language.clear();
        }
        asrConfig.language = language;

        if (backend == "mimo") {
            // MiMo runs on the OpenAI-compatible engine with api-key auth
            // and chat format; normalize its defaults here.
            if (asrConfig.apiEndpoint.empty()
                || asrConfig.apiEndpoint == "https://api.openai.com/v1") {
                asrConfig.apiEndpoint = "https://api.xiaomimimo.com/v1";
            }
            if (asrConfig.modelName.empty() || asrConfig.modelName == "whisper-1") {
                asrConfig.modelName = "mimo-v2.5-asr";
                openaiConfig_.model.setValue(asrConfig.modelName);
            }
            if (asrConfig.language.empty()) {
                asrConfig.language = "auto";
            }
            asrConfig.apiMode = "chat";
            asrConfig.authScheme = "api-key";
        }

        FCITX_INFO() << "[voice-input] OpenAI config: endpoint="
                     << asrConfig.apiEndpoint
                     << " model=" << asrConfig.modelName
                     << " apiMode=" << asrConfig.apiMode
                     << " enableItn=" << asrConfig.enableItn;
        if (asrConfig.apiMode == "realtime") {
            asr = std::make_unique<RealtimeAsrEngine>();
        } else {
            asr = std::make_unique<OpenaiAsrEngine>();
        }
    }

    if (asr->Init(asrConfig)) {
        FCITX_INFO() << "[voice-input] ASR init OK: " << asr->Name();
        return asr;
    }

    FCITX_WARN() << "[voice-input] ASR init failed: " << backend;
    return nullptr;
}

void VoiceInputEngine::ReloadActiveAsrClient() {
    auto asr = CreateAsrEngine();
    if (asr) {
        pipeline_->SetAsrEngine(std::move(asr));
        FCITX_INFO() << "[voice-input] ASR client replaced";
    } else {
        FCITX_WARN() << "[voice-input] ASR client NOT replaced (init failed)";
        SetStatus(_("语音识别未配置"));
    }
    ReloadLLMClient();
}

void VoiceInputEngine::ReloadLLMClient() {
    bool llmEnabled = openaiConfig_.llmEnabled.value();
    std::string llmModel = openaiConfig_.llmModel.value();
    pipeline_->SetLLMStream(openaiConfig_.llmStream.value());
    if (!llmEnabled || llmModel.empty()) {
        pipeline_->SetLLMClient(nullptr);
        return;
    }
    auto llmConfig = LLMClient::Config{};
    llmConfig.endpoint = *openaiConfig_.baseUrl;
    llmConfig.apiKey = *openaiConfig_.apiKey;
    llmConfig.model = llmModel;
    llmConfig.systemPrompt = *openaiConfig_.llmSystemPrompt;
    if (*config_.activeBackend == "mimo") {
        if (llmConfig.endpoint.empty()
            || llmConfig.endpoint == "https://api.openai.com/v1") {
            llmConfig.endpoint = "https://api.xiaomimimo.com/v1";
        }
    }

    auto llm = std::make_unique<LLMClient>(std::move(llmConfig));
    pipeline_->SetLLMClient(std::move(llm));
    FCITX_INFO() << "[voice-input] LLM post-processing enabled: model=" << llmModel;
}

void VoiceInputEngine::InitializeIfNeeded() {
    if (initialized_) return;
    initialized_ = true;

    pipeline_->SetResultCallback(
        [this](const std::string& text) {
            OnAsrResult(text);
        });

    pipeline_->SetVadStatusCallback(
        [this](bool speaking) { OnVadStatus(speaking); });

    pipeline_->SetLevelCallback(
        [this](int level) {
            audioLevel_.store(level);
        });

    // Persistent level timer, created once on the main thread. All state it
    // reads (recording_, audioLevel_) is atomic, so it never races with the
    // VAD worker; the old per-session create/reset crossed threads.
    levelTimer_ = instance_->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, 0, 200000,
        [this](EventSourceTime*, uint64_t) {
            if (!recording_.load()) return true;
            int lvl = audioLevel_.load();
            std::string bar;
            for (int i = 0; i < 10; i++)
                bar += (i < lvl) ? "█" : "░";
            SetStatus(std::string(_("录音中...")) + " [" + bar + "]");
            return true;
        });

    pipeline_->Init(config_);

    ReloadActiveAsrClient();
}

} // namespace fcitx

class VoiceInputAddonFactory : public fcitx::AddonFactory {
public:
    fcitx::AddonInstance* create(fcitx::AddonManager* manager) override {
        return new fcitx::VoiceInputEngine(manager->instance());
    }
};
FCITX_ADDON_FACTORY(VoiceInputAddonFactory);
