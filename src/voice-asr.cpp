#include <fcitx-utils/eventdispatcher.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <fcitx/action.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/event.h>
#include <fcitx/inputpanel.h>
#include <fcitx/inputcontext.h>
#include <fcitx/instance.h>
#include <fcitx/statusarea.h>
#include <fcitx/text.h>
#include <fcitx/userinterfacemanager.h>

#include <curl/curl.h>
#include <curl/websockets.h>
#include <json/json.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <poll.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

FCITX_DEFINE_LOG_CATEGORY(voiceasr, "voice-asr");
#define VOICEASR_INFO() FCITX_LOGC(voiceasr, Info)
#define VOICEASR_WARN() FCITX_LOGC(voiceasr, Warn)

namespace {

struct VoiceConfig {
    std::string apiKey;
    std::string endpoint = "wss://dashscope.aliyuncs.com/api-ws/v1/inference/";
    std::string model = "paraformer-realtime-v2";
    std::string ffmpegFormat = "pulse";
    std::string ffmpegInput = "default";
    std::string hotkey = "Control+Alt+space";
    int sampleRate = 16000;
    int maxSeconds = 60;
    int streamChunkMs = 100;
    bool punctuation = true;
    bool inverseTextNormalization = true;
    bool commitTrailingSpace = false;
    bool dataInspection = true;
    bool desktopNotifications = false;
    bool inlineTips = true;
};

std::string trim(std::string value) {
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

bool parseBool(const std::string &value, bool fallback) {
    const auto normalized = trim(value);
    if (normalized == "1" || normalized == "true" || normalized == "True" ||
        normalized == "yes" || normalized == "on") {
        return true;
    }
    if (normalized == "0" || normalized == "false" || normalized == "False" ||
        normalized == "no" || normalized == "off") {
        return false;
    }
    return fallback;
}

std::optional<int> parseInt(const std::string &value) {
    try {
        size_t used = 0;
        int result = std::stoi(trim(value), &used);
        if (used == trim(value).size()) {
            return result;
        }
    } catch (...) {
    }
    return std::nullopt;
}

std::filesystem::path configPath() {
    if (const char *xdg = std::getenv("XDG_CONFIG_HOME")) {
        return std::filesystem::path(xdg) / "fcitx5" / "fcitx-voice.conf";
    }
    if (const char *home = std::getenv("HOME")) {
        return std::filesystem::path(home) / ".config" / "fcitx5" /
               "fcitx-voice.conf";
    }
    return {};
}

void applyConfigValue(VoiceConfig &config, const std::string &key,
                      const std::string &value) {
    if (key == "ApiKey" || key == "DASHSCOPE_API_KEY") {
        config.apiKey = value;
    } else if (key == "DashScopeEndpoint" || key == "Endpoint") {
        config.endpoint = value;
    } else if (key == "Model") {
        config.model = value;
    } else if (key == "FFmpegFormat") {
        config.ffmpegFormat = value;
    } else if (key == "FFmpegInput") {
        config.ffmpegInput = value;
    } else if (key == "Hotkey") {
        config.hotkey = value;
    } else if (key == "SampleRate") {
        if (auto parsed = parseInt(value)) {
            config.sampleRate = *parsed;
        }
    } else if (key == "MaxSeconds") {
        if (auto parsed = parseInt(value)) {
            config.maxSeconds = *parsed;
        }
    } else if (key == "StreamChunkMs") {
        if (auto parsed = parseInt(value)) {
            config.streamChunkMs = *parsed;
        }
    } else if (key == "Punctuation") {
        config.punctuation = parseBool(value, config.punctuation);
    } else if (key == "InverseTextNormalization") {
        config.inverseTextNormalization =
            parseBool(value, config.inverseTextNormalization);
    } else if (key == "CommitTrailingSpace") {
        config.commitTrailingSpace = parseBool(value, config.commitTrailingSpace);
    } else if (key == "DataInspection") {
        config.dataInspection = parseBool(value, config.dataInspection);
    } else if (key == "DesktopNotifications") {
        config.desktopNotifications = parseBool(value, config.desktopNotifications);
    } else if (key == "InlineTips") {
        config.inlineTips = parseBool(value, config.inlineTips);
    }
}

VoiceConfig loadConfig() {
    VoiceConfig config;

    if (const char *value = std::getenv("DASHSCOPE_API_KEY")) {
        config.apiKey = value;
    }
    if (const char *value = std::getenv("DASHSCOPE_WEBSOCKET_ENDPOINT")) {
        config.endpoint = value;
    }

    std::ifstream file(configPath());
    std::string line;
    while (std::getline(file, line)) {
        auto comment = line.find('#');
        if (comment != std::string::npos) {
            line.resize(comment);
        }
        auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        applyConfigValue(config, trim(line.substr(0, separator)),
                         trim(line.substr(separator + 1)));
    }

    return config;
}

std::filesystem::path tempAudioPath() {
    std::ostringstream name;
    name << "fcitx-voice-" << getpid() << ".pcm";
    return std::filesystem::temp_directory_path() / name.str();
}

void notify(const std::string &summary, const std::string &body,
            const std::string &urgency = "normal") {
    const auto pid = fork();
    if (pid != 0) {
        return;
    }

    execlp("notify-send", "notify-send", "-a", "fcitx5-voice-asr", "-u",
           urgency.c_str(), "-i", "audio-input-microphone", summary.c_str(),
           body.c_str(), static_cast<char *>(nullptr));
    _exit(127);
}

void setInlineTip(fcitx::InputContext *ic, const std::string &message) {
    if (!ic) {
        return;
    }
    ic->inputPanel().setAuxUp(fcitx::Text(message));
    ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel, true);
}

void clearInlineTip(fcitx::InputContext *ic) {
    if (!ic) {
        return;
    }
    ic->inputPanel().setAuxUp(fcitx::Text());
    ic->updateUserInterface(fcitx::UserInterfaceComponent::InputPanel, true);
}

std::vector<char> readFile(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("无法读取录音文件");
    }
    return {std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>()};
}

std::string randomTaskId() {
    static constexpr char chars[] = "0123456789abcdef";
    std::random_device device;
    std::mt19937 generator(device());
    std::uniform_int_distribution<int> dist(0, 15);

    std::string result;
    result.reserve(32);
    for (int i = 0; i < 32; ++i) {
        result.push_back(chars[dist(generator)]);
    }
    return result;
}

std::string jsonToString(const Json::Value &value) {
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    return Json::writeString(builder, value);
}

Json::Value parseJson(const std::string &text) {
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errors;
    std::istringstream stream(text);
    if (!Json::parseFromStream(builder, stream, &root, &errors)) {
        throw std::runtime_error("解析 DashScope 响应失败: " + errors);
    }
    return root;
}

curl_socket_t activeSocket(CURL *curl) {
    curl_socket_t socket = CURL_SOCKET_BAD;
    const auto code = curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &socket);
    if (code != CURLE_OK || socket == CURL_SOCKET_BAD) {
        throw std::runtime_error("获取 WebSocket socket 失败");
    }
    return socket;
}

void waitForSocket(CURL *curl, short events, const std::string &operation) {
    pollfd fd{};
    fd.fd = activeSocket(curl);
    fd.events = events;

    const auto rc = poll(&fd, 1, 30000);
    if (rc < 0) {
        throw std::runtime_error(operation + "失败: poll 出错");
    }
    if (rc == 0) {
        throw std::runtime_error(operation + "超时");
    }
    if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        throw std::runtime_error(operation + "失败: WebSocket 已断开");
    }
}

void sendWsText(CURL *curl, const std::string &message) {
    while (true) {
        size_t sent = 0;
        const auto code = curl_ws_send(curl, message.data(), message.size(),
                                       &sent, 0, CURLWS_TEXT);
        if (code == CURLE_AGAIN) {
            waitForSocket(curl, POLLOUT, "等待发送 WebSocket 文本");
            continue;
        }
        if (code != CURLE_OK || sent != message.size()) {
            throw std::runtime_error("发送 WebSocket 文本失败: " +
                                     std::string(curl_easy_strerror(code)));
        }
        return;
    }
}

void sendWsBinary(CURL *curl, const char *data, size_t size) {
    while (true) {
        size_t sent = 0;
        const auto code = curl_ws_send(curl, data, size, &sent, 0, CURLWS_BINARY);
        if (code == CURLE_AGAIN) {
            waitForSocket(curl, POLLOUT, "等待发送音频");
            continue;
        }
        if (code != CURLE_OK || sent != size) {
            throw std::runtime_error("发送音频失败: " +
                                     std::string(curl_easy_strerror(code)));
        }
        return;
    }
}

std::string recvWsText(CURL *curl) {
    std::string message;
    std::array<char, 8192> buffer{};

    while (true) {
        size_t received = 0;
        const curl_ws_frame *meta = nullptr;
        const auto code =
            curl_ws_recv(curl, buffer.data(), buffer.size(), &received, &meta);
        if (code == CURLE_AGAIN) {
            waitForSocket(curl, POLLIN, "等待接收 WebSocket 消息");
            continue;
        }
        if (code != CURLE_OK) {
            throw std::runtime_error("接收 WebSocket 消息失败: " +
                                     std::string(curl_easy_strerror(code)));
        }
        if (meta && (meta->flags & CURLWS_CLOSE)) {
            throw std::runtime_error("DashScope 提前关闭 WebSocket");
        }
        if (meta && (meta->flags & CURLWS_TEXT)) {
            message.append(buffer.data(), received);
            if (meta->bytesleft == 0) {
                return message;
            }
        }
    }
}

std::string eventName(const Json::Value &message) {
    const auto &header = message["header"];
    if (header.isMember("event") && header["event"].isString()) {
        return header["event"].asString();
    }
    return {};
}

void throwIfTaskFailed(const Json::Value &message) {
    const auto &header = message["header"];
    if (header.isMember("error_code")) {
        std::string error = header["error_code"].asString();
        if (header.isMember("error_message")) {
            error += ": " + header["error_message"].asString();
        }
        throw std::runtime_error(error);
    }
}

std::string sentenceText(const Json::Value &message) {
    const auto &sentence = message["payload"]["output"]["sentence"];
    if (sentence.isMember("text") && sentence["text"].isString()) {
        return sentence["text"].asString();
    }
    return {};
}

bool sentenceFinished(const Json::Value &message) {
    const auto &sentence = message["payload"]["output"]["sentence"];
    return sentence.isMember("sentence_end") && sentence["sentence_end"].asBool();
}

std::string runTaskMessage(const VoiceConfig &config,
                           const std::string &taskId) {
    Json::Value root;
    root["header"]["action"] = "run-task";
    root["header"]["task_id"] = taskId;
    root["header"]["streaming"] = "duplex";
    root["payload"]["task_group"] = "audio";
    root["payload"]["task"] = "asr";
    root["payload"]["function"] = "recognition";
    root["payload"]["model"] = config.model;
    root["payload"]["parameters"]["format"] = "pcm";
    root["payload"]["parameters"]["sample_rate"] = config.sampleRate;
    root["payload"]["parameters"]["enable_punctuation_prediction"] =
        config.punctuation;
    root["payload"]["parameters"]["enable_inverse_text_normalization"] =
        config.inverseTextNormalization;
    root["payload"]["input"] = Json::objectValue;
    return jsonToString(root);
}

std::string finishTaskMessage(const std::string &taskId) {
    Json::Value root;
    root["header"]["action"] = "finish-task";
    root["header"]["task_id"] = taskId;
    root["header"]["streaming"] = "duplex";
    root["payload"]["input"] = Json::objectValue;
    return jsonToString(root);
}

void waitForTaskStarted(CURL *curl) {
    while (true) {
        auto message = parseJson(recvWsText(curl));
        throwIfTaskFailed(message);
        const auto event = eventName(message);
        if (event == "task-started") {
            return;
        }
        if (event == "task-failed") {
            throw std::runtime_error("DashScope task failed");
        }
    }
}

std::string collectResultUntilFinished(CURL *curl) {
    std::string finalText;
    std::string partialText;

    while (true) {
        auto message = parseJson(recvWsText(curl));
        throwIfTaskFailed(message);
        const auto event = eventName(message);
        if (event == "result-generated") {
            const auto text = sentenceText(message);
            if (text.empty()) {
                continue;
            }
            if (sentenceFinished(message)) {
                finalText += text;
                partialText.clear();
            } else {
                partialText = text;
            }
        } else if (event == "task-finished") {
            return finalText.empty() ? partialText : finalText;
        } else if (event == "task-failed") {
            throw std::runtime_error("DashScope task failed");
        }
    }
}

std::string transcribeWithDashScope(const VoiceConfig &config,
                                    const std::filesystem::path &audioPath) {
    if (config.apiKey.empty()) {
        throw std::runtime_error("缺少 ApiKey，请在 fcitx-voice.conf 中设置 ApiKey=sk-...");
    }

    auto audio = readFile(audioPath);
    if (audio.empty()) {
        throw std::runtime_error("录音为空");
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("初始化 curl 失败");
    }

    struct curl_slist *headers = nullptr;
    try {
        const auto authHeader = "Authorization: Bearer " + config.apiKey;
        headers = curl_slist_append(headers, authHeader.c_str());
        if (config.dataInspection) {
            headers = curl_slist_append(headers, "X-DashScope-DataInspection: enable");
        }

        curl_easy_setopt(curl, CURLOPT_URL, config.endpoint.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);

        const auto code = curl_easy_perform(curl);
        if (code != CURLE_OK) {
            throw std::runtime_error("连接 DashScope WebSocket 失败: " +
                                     std::string(curl_easy_strerror(code)));
        }

        const auto taskId = randomTaskId();
        sendWsText(curl, runTaskMessage(config, taskId));
        waitForTaskStarted(curl);

        const auto bytesPerMs = static_cast<size_t>(config.sampleRate * 2 / 1000);
        const auto chunkSize =
            std::max<size_t>(bytesPerMs * std::max(1, config.streamChunkMs), 320);
        for (size_t offset = 0; offset < audio.size(); offset += chunkSize) {
            const auto size = std::min(chunkSize, audio.size() - offset);
            sendWsBinary(curl, audio.data() + offset, size);
        }

        sendWsText(curl, finishTaskMessage(taskId));
        auto result = collectResultUntilFinished(curl);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return result;
    } catch (...) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        throw;
    }
}

class Recorder {
public:
    bool running() const { return pid_ > 0; }
    const std::filesystem::path &path() const { return path_; }

    void start(const VoiceConfig &config) {
        if (running()) {
            return;
        }

        path_ = tempAudioPath();
        std::filesystem::remove(path_);

        pid_ = fork();
        if (pid_ < 0) {
            pid_ = -1;
            throw std::runtime_error("启动 ffmpeg 失败");
        }
        if (pid_ == 0) {
            execlp("ffmpeg", "ffmpeg", "-hide_banner", "-loglevel", "error",
                   "-f", config.ffmpegFormat.c_str(), "-i",
                   config.ffmpegInput.c_str(), "-t",
                   std::to_string(config.maxSeconds).c_str(), "-ac", "1", "-ar",
                   std::to_string(config.sampleRate).c_str(), "-f", "s16le",
                   "-y", path_.c_str(), static_cast<char *>(nullptr));
            _exit(127);
        }
    }

    std::filesystem::path stop() {
        if (!running()) {
            return path_;
        }
        kill(pid_, SIGINT);
        int status = 0;
        waitpid(pid_, &status, 0);
        pid_ = -1;
        return path_;
    }

private:
    pid_t pid_ = -1;
    std::filesystem::path path_;
};

class VoiceAsr;

class VoiceAction final : public fcitx::SimpleAction {
public:
    explicit VoiceAction(VoiceAsr *owner) : owner_(owner) {}
    void activate(fcitx::InputContext *ic) override;

private:
    VoiceAsr *owner_;
};

class VoiceAsr final : public fcitx::AddonInstance {
public:
    explicit VoiceAsr(fcitx::Instance *instance) : instance_(instance) {
        reloadConfig();
        action_ = std::make_unique<VoiceAction>(this);
        action_->setShortText("Voice ASR");
        action_->setLongText("Toggle voice recognition");
        action_->setIcon("audio-input-microphone");
        action_->setCheckable(true);
        action_->setHotkey(hotkeys_);
        action_->registerAction("voice-asr", &instance_->userInterfaceManager());

        eventHandler_ = instance_->watchEvent(
            fcitx::EventType::InputContextKeyEvent,
            fcitx::EventWatcherPhase::PostInputMethod,
            [this](fcitx::Event &event) { handleKeyEvent(event); });

        VOICEASR_INFO() << "Voice ASR loaded";
    }

    ~VoiceAsr() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (recorder_.running()) {
                recorder_.stop();
            }
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void reloadConfig() override {
        config_ = loadConfig();
        hotkeys_ = fcitx::Key::keyListFromString(config_.hotkey);
        if (action_) {
            action_->setHotkey(hotkeys_);
        }
    }

    void toggle(fcitx::InputContext *ic) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (recorder_.running()) {
            stopLocked(ic);
        } else {
            startLocked(ic);
        }
        if (action_) {
            action_->setChecked(recorder_.running());
            action_->update(ic);
        }
    }

private:
    void handleKeyEvent(fcitx::Event &event) {
        auto &keyEvent = static_cast<fcitx::KeyEvent &>(event);
        if (keyEvent.isRelease() || hotkeys_.empty() ||
            !keyEvent.key().checkKeyList(hotkeys_)) {
            return;
        }

        keyEvent.filterAndAccept();
        toggle(keyEvent.inputContext());
    }

    void updateBadge(fcitx::InputContext *ic, const std::string &label,
                     const std::string &icon) {
        if (!action_) {
            return;
        }
        action_->setShortText(label);
        action_->setIcon(icon);
        action_->update(ic);
    }

    void showInlineTip(fcitx::InputContext *ic, const std::string &message) {
        if (!ic || !config_.inlineTips) {
            return;
        }
        setInlineTip(ic, message);
    }

    void clearInlineTipNow(fcitx::InputContext *ic) {
        if (!ic || !config_.inlineTips) {
            return;
        }
        clearInlineTip(ic);
    }

    void maybeNotify(const std::string &summary, const std::string &body,
                     const std::string &urgency = "normal") {
        if (config_.desktopNotifications) {
            notify(summary, body, urgency);
        }
    }

    void clearInlineTipLater(fcitx::TrackableObjectReference<fcitx::InputContext> context,
                             int delayMs = 1400) {
        if (!config_.inlineTips) {
            return;
        }
        auto dispatcher = &instance_->eventDispatcher();
        std::thread([context, dispatcher, delayMs]() mutable {
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
            dispatcher->schedule([context]() mutable {
                if (auto *target = context.get()) {
                    clearInlineTip(target);
                }
            });
        }).detach();
    }

    void startLocked(fcitx::InputContext *ic) {
        if (worker_.joinable()) {
            worker_.join();
        }
        config_ = loadConfig();
        hotkeys_ = fcitx::Key::keyListFromString(config_.hotkey);
        recorder_.start(config_);
        VOICEASR_INFO() << "Recording started";
        updateBadge(ic, "🎙", "audio-input-microphone");
        showInlineTip(ic, "🎙 录音中");
        maybeNotify("语音输入", "开始录音，再按一次快捷键停止");
    }

    void stopLocked(fcitx::InputContext *ic) {
        auto audioPath = recorder_.stop();
        auto config = config_;
        auto dispatcher = &instance_->eventDispatcher();
        auto context = ic ? ic->watch() : fcitx::TrackableObjectReference<fcitx::InputContext>();
        VOICEASR_INFO() << "Recording stopped";
        updateBadge(ic, "🔴", "media-record");
        showInlineTip(ic, "🔴 正在识别");
        maybeNotify("语音输入", "录音结束，正在识别");

        if (worker_.joinable()) {
            worker_.join();
        }
        worker_ = std::thread([this, audioPath, config, dispatcher, context]() mutable {
            std::string text;
            std::string error;
            try {
                text = transcribeWithDashScope(config, audioPath);
                if (config.commitTrailingSpace && !text.empty()) {
                    text += " ";
                }
            } catch (const std::exception &e) {
                error = e.what();
            }
            std::filesystem::remove(audioPath);

            dispatcher->schedule(
                [this, context, text = std::move(text),
                 error = std::move(error)]() mutable {
                    if (!context.isValid()) {
                        return;
                    }
                    auto *target = context.get();
                    if (!error.empty()) {
                        VOICEASR_WARN() << "ASR failed: " << error;
                        updateBadge(target, "✕", "dialog-error");
                        showInlineTip(target, "✕ 识别失败");
                        clearInlineTipLater(context);
                        maybeNotify("语音输入失败", error, "critical");
                        return;
                    }
                    if (target && !text.empty()) {
                        target->commitString(text);
                        updateBadge(target, "✓", "emblem-ok");
                        showInlineTip(target, "✓ 已输入");
                        clearInlineTipLater(context);
                        maybeNotify("语音输入", "识别完成，文字已输入");
                    } else if (text.empty()) {
                        updateBadge(target, "○", "audio-input-microphone");
                        showInlineTip(target, "○ 没有识别到文字");
                        clearInlineTipLater(context);
                        maybeNotify("语音输入", "没有识别到文字", "low");
                    }
                });
        });
    }

    fcitx::Instance *instance_;
    VoiceConfig config_;
    fcitx::KeyList hotkeys_;
    std::unique_ptr<VoiceAction> action_;
    std::unique_ptr<fcitx::HandlerTableEntry<fcitx::EventHandler>> eventHandler_;
    std::mutex mutex_;
    Recorder recorder_;
    std::thread worker_;
};

void VoiceAction::activate(fcitx::InputContext *ic) { owner_->toggle(ic); }

class VoiceAsrFactory final : public fcitx::AddonFactory {
public:
    fcitx::AddonInstance *create(fcitx::AddonManager *manager) override {
        return new VoiceAsr(manager->instance());
    }
};

} // namespace

FCITX_ADDON_FACTORY(VoiceAsrFactory)
