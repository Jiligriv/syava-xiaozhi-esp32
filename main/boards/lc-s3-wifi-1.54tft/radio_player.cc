#include "radio_player.h"
#include "application.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <cJSON.h>
#include <esp_audio_dec_default.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "audio_codec.h"
#include "board.h"
#include "mcp_server.h"

namespace {
constexpr const char* kTag = "RadioPlayer";
constexpr const char* kUserAgent = "SyavaESP32/1.0";
constexpr const char* kApiSubdomains[] = {"de1", "nl1", "at1", "de2", "fi1"};
constexpr const char* kApiDomainSuffix = ".api.radio-browser" ".info";
constexpr size_t kRingCapacity = 48 * 1024;  // 128 KB jitter-буфер (~3–8 сек MP3)
constexpr size_t kPrebufferBytes = 16 * 1024;  // старт после накопления 32 KB


class Mp3RingBuffer {
public:
    Mp3RingBuffer() {
        capacity_ = kRingCapacity;
        buf_ = static_cast<uint8_t*>(
            heap_caps_malloc(capacity_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf_ == nullptr) {
            buf_ = static_cast<uint8_t*>(std::malloc(capacity_));
        }
        if (buf_ == nullptr) {
            capacity_ = 24 * 1024;
            buf_ = static_cast<uint8_t*>(std::malloc(capacity_));
        }
    }
    ~Mp3RingBuffer() {
        if (buf_ != nullptr) {
            std::free(buf_);
        }
    }

    bool Valid() const { return buf_ != nullptr; }

    size_t Available() const {
        std::lock_guard<std::mutex> lock(mu_);
        return count_;
    }

    size_t Write(const uint8_t* data, size_t len) {
        std::lock_guard<std::mutex> lock(mu_);
        const size_t space = capacity_ - count_;
        const size_t n = std::min(len, space);
        if (n == 0) {
            return 0;
        }
        const size_t first = std::min(n, capacity_ - head_);
        std::memcpy(buf_ + head_, data, first);
        if (n > first) {
            std::memcpy(buf_, data + first, n - first);
        }
        head_ = (head_ + n) % capacity_;
        count_ += n;
        return n;
    }

    size_t Read(uint8_t* dst, size_t max_len) {
        std::lock_guard<std::mutex> lock(mu_);
        const size_t n = std::min(max_len, count_);
        if (n == 0) {
            return 0;
        }
        const size_t first = std::min(n, capacity_ - tail_);
        std::memcpy(dst, buf_ + tail_, first);
        if (n > first) {
            std::memcpy(dst + first, buf_, n - first);
        }
        tail_ = (tail_ + n) % capacity_;
        count_ -= n;
        return n;
    }

private:
    mutable std::mutex mu_;
    uint8_t* buf_ = nullptr;
    size_t capacity_ = kRingCapacity;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
};

struct NetReaderCtx {
    esp_http_client_handle_t client = nullptr;
    Mp3RingBuffer* ring = nullptr;
    std::atomic<bool>* stop = nullptr;
    std::atomic<bool> done{false};
};
}  // namespace

RadioPlayer& RadioPlayer::GetInstance() {
    static RadioPlayer instance;
    return instance;
}

void RadioPlayer::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.radio.search_and_play",
        "Search internet radio station in Radio Browser by name or genre tag (use English/Latin) and start playback.",
        PropertyList({
            Property("name", kPropertyTypeString, std::string("")),
            Property("tag", kPropertyTypeString, std::string("")),
        }),
        [this](const PropertyList& props) -> ReturnValue {
            std::string name = props["name"].value<std::string>();
            std::string tag = props["tag"].value<std::string>();
            return SearchAndPlay(name, tag);
        });

    mcp.AddTool(
        "self.radio.stop",
        "Stop currently playing internet radio.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            paused_by_reminder_.store(false);
            Stop();
            return std::string("Radio stopped.");
        });

    mcp.AddTool(
        "self.radio.status",
        "Return current internet radio playback status and station name.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            if (!IsPlaying()) {
                return std::string("Radio is stopped.");
            }
            return std::string("Playing: ") + CurrentStation();
        });
}

std::string RadioPlayer::CurrentStation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_name_;
}

std::string RadioPlayer::UrlEncode(const std::string& value) {
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out.append(buf);
        }
    }
    return out;
}

bool RadioPlayer::HttpGet(const std::string& url, std::string& out_body) {
    out_body.clear();
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.user_agent = kUserAgent;
    cfg.timeout_ms = 6000;
    cfg.buffer_size = 2048;
    cfg.max_redirection_count = 5;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_data = &out_body;
    cfg.event_handler = [](esp_http_client_event_t* evt) -> esp_err_t {
        if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != nullptr &&
            evt->data != nullptr && evt->data_len > 0) {
            auto* body = static_cast<std::string*>(evt->user_data);
            if (body->size() < 16384) {
                const size_t take = std::min<size_t>(evt->data_len, 16384 - body->size());
                body->append(static_cast<const char*>(evt->data), take);
            }
        }
        return ESP_OK;
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        ESP_LOGW(kTag, "http_client_init failed: %s", url.c_str());
        return false;
    }
    esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || status < 200 || status >= 300) {
        ESP_LOGW(kTag, "HTTP failed err=%s status=%d url=%s",
                 esp_err_to_name(err), status, url.c_str());
        out_body.clear();
        return false;
    }
    ESP_LOGI(kTag, "HTTP %d, got %u bytes from %s",
             status, static_cast<unsigned>(out_body.size()), url.c_str());
    return !out_body.empty();
}

std::vector<RadioStation> RadioPlayer::QueryRadioBrowser(const std::string& name,
                                                         const std::string& tag) {
    std::string query = "/json/stations/search?codec=MP3&hidebroken=true&order=votes&reverse=true&limit=5";
    if (!name.empty()) {
        query += "&name=" + UrlEncode(name);
    }
    if (!tag.empty()) {
        query += "&tag=" + UrlEncode(tag);
    }

    std::string body;
    for (const char* sub : kApiSubdomains) {
        std::string api_url = std::string("https://") + sub + kApiDomainSuffix + query;
        if (HttpGet(api_url, body)) {
            if (!body.empty() && body.front() == '[') {
                break;
            }
            ESP_LOGW(kTag, "Non-JSON response (head): %.120s", body.c_str());
            body.clear();
        }
    }

    std::vector<RadioStation> stations;
    cJSON* root = cJSON_Parse(body.c_str());
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return stations;
    }

    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        cJSON* j_name = cJSON_GetObjectItem(item, "name");
        cJSON* j_resolved = cJSON_GetObjectItem(item, "url_resolved");
        cJSON* j_url = cJSON_GetObjectItem(item, "url");
        const char* stream_url = (cJSON_IsString(j_resolved) && j_resolved->valuestring[0] != '\0')
                                     ? j_resolved->valuestring
                                     : (cJSON_IsString(j_url) ? j_url->valuestring : nullptr);
        if (stream_url == nullptr || stream_url[0] == '\0') {
            continue;
        }
        RadioStation st;
        st.name = cJSON_IsString(j_name) ? j_name->valuestring : "Radio";
        st.url = stream_url;
        stations.push_back(std::move(st));
    }
    cJSON_Delete(root);

    auto has_whole_word = [](const std::string& text, const std::string& word) {
        size_t pos = text.find(word);
        while (pos != std::string::npos) {
            const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(text[pos - 1]));
            const size_t end = pos + word.size();
            const bool right_ok = (end == text.size()) || !std::isalnum(static_cast<unsigned char>(text[end]));
            if (left_ok && right_ok) {
                return true;
            }
            pos = text.find(word, pos + 1);
        }
        return false;
    };

    std::string name_lc = name;
    std::transform(name_lc.begin(), name_lc.end(), name_lc.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string radio_phrase = name_lc.empty() ? std::string() : ("radio " + name_lc);

    std::stable_sort(stations.begin(), stations.end(),
                     [&name_lc, &radio_phrase, &has_whole_word](const RadioStation& a, const RadioStation& b) {
                         if (!name_lc.empty()) {
                             std::string an = a.name;
                             std::string bn = b.name;
                             std::transform(an.begin(), an.end(), an.begin(),
                                            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                             std::transform(bn.begin(), bn.end(), bn.begin(),
                                            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                             const bool a_phrase = (an.find(radio_phrase) != std::string::npos);
                             const bool b_phrase = (bn.find(radio_phrase) != std::string::npos);
                             if (a_phrase != b_phrase) {
                                 return a_phrase;
                             }
                             const bool a_word = has_whole_word(an, name_lc);
                             const bool b_word = has_whole_word(bn, name_lc);
                             if (a_word != b_word) {
                                 return a_word;
                             }
                         }
                         const bool a_http = (a.url.rfind("http://", 0) == 0);
                         const bool b_http = (b.url.rfind("http://", 0) == 0);
                         return a_http && !b_http;
                     });

    return stations;
}

std::string RadioPlayer::SearchAndPlay(const std::string& name, const std::string& tag) {
    if (name.empty() && tag.empty()) {
        return std::string("Specify station name or genre tag.");
    }
    auto stations = QueryRadioBrowser(name, tag);
    if (stations.empty()) {
        return std::string("No matching MP3 stations found.");
    }

    paused_by_reminder_.store(false);
    for (const auto& st : stations) {
        if (PlayUrl(st.name, st.url)) {
            return std::string("Playing radio: ") + st.name;
        }
    }
    return std::string("Found stations, but failed to open stream.");
}

bool RadioPlayer::PlayUrl(const std::string& station_name, const std::string& url) {
    Stop();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_name_ = station_name;
        current_url_ = url;
    }
    stop_requested_.store(false);
    playing_.store(true);

    TaskHandle_t handle = nullptr;
    BaseType_t ok = xTaskCreate(
        [](void* arg) {
            auto* self = static_cast<RadioPlayer*>(arg);
            self->StreamTask();
            self->task_handle_ = nullptr;
            vTaskDelete(nullptr);
        },
        "radio_stream", 8192, this, 4, &handle);
    if (ok != pdPASS) {
        playing_.store(false);
        return false;
    }
    task_handle_ = handle;
    return true;
}

void RadioPlayer::Stop() {
    stop_requested_.store(true);
    for (int i = 0; i < 60 && task_handle_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    playing_.store(false);
}

void RadioPlayer::PauseForReminder() {
    if (IsPlaying()) {
        paused_by_reminder_.store(true);
        Stop();
    }
}

void RadioPlayer::ResumeAfterReminder() {
    if (!paused_by_reminder_.exchange(false)) {
        return;
    }
    std::string name;
    std::string url;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        name = current_name_;
        url = current_url_;
    }
    if (!url.empty()) {
        PlayUrl(name, url);
    }
}

void RadioPlayer::StreamTask() {
    std::string url;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        url = current_url_;
    }

    Mp3RingBuffer ring;
    if (!ring.Valid()) {
        ESP_LOGE(kTag, "Failed to allocate ring buffer");
        playing_.store(false);
        return;
    }

    static bool dec_registered = false;
    if (!dec_registered) {
        esp_audio_dec_register_default();
        esp_audio_simple_dec_register_default();
        dec_registered = true;
    }

    esp_audio_simple_dec_cfg_t dec_cfg = {};
    dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_handle_t decoder = nullptr;
    if (esp_audio_simple_dec_open(&dec_cfg, &decoder) != ESP_AUDIO_ERR_OK || decoder == nullptr) {
        ESP_LOGE(kTag, "Failed to open MP3 simple decoder");
        playing_.store(false);
        return;
    }

    esp_http_client_handle_t client = nullptr;
    for (int hop = 0; hop < 5 && !stop_requested_.load(); ++hop) {
        esp_http_client_config_t http_cfg = {};
        http_cfg.url = url.c_str();
        http_cfg.user_agent = kUserAgent;
        http_cfg.timeout_ms = 8000;
        http_cfg.buffer_size = 8192;
        http_cfg.crt_bundle_attach = esp_crt_bundle_attach;

        client = esp_http_client_init(&http_cfg);
        if (client == nullptr || esp_http_client_open(client, 0) != ESP_OK) {
            ESP_LOGW(kTag, "Failed to connect stream: %s", url.c_str());
            if (client != nullptr) {
                esp_http_client_cleanup(client);
                client = nullptr;
            }
            break;
        }
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            esp_err_t rerr = esp_http_client_set_redirection(client);
            char next_url[512] = {};
            if (rerr == ESP_OK && esp_http_client_get_url(client, next_url, sizeof(next_url)) == ESP_OK &&
                next_url[0] != '\0') {
                ESP_LOGI(kTag, "Redirect %d -> %s", status, next_url);
                url = next_url;
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                client = nullptr;
                continue;
            }
        }
        ESP_LOGI(kTag, "Stream opened: status=%d url=%s", status, url.c_str());
        if (status < 200 || status >= 300) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            client = nullptr;
        }
        break;
    }

    if (client == nullptr) {
        esp_audio_simple_dec_close(decoder);
        playing_.store(false);
        return;
    }

    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    NetReaderCtx net_ctx;
    net_ctx.client = client;
    net_ctx.ring = &ring;
    net_ctx.stop = &stop_requested_;

    xTaskCreate(
        [](void* arg) {
            auto* ctx = static_cast<NetReaderCtx*>(arg);
            std::vector<uint8_t> net_buf(4096);
            int idle_retries = 0;
            while (!ctx->stop->load()) {
                int n = esp_http_client_read(
                    ctx->client, reinterpret_cast<char*>(net_buf.data()), net_buf.size());
                if (n == -ESP_ERR_HTTP_EAGAIN || n == 0) {
                    if (++idle_retries > 80) {
                        ESP_LOGW(kTag, "Net reader stalled");
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(25));
                    continue;
                }
                if (n < 0) {
                    ESP_LOGW(kTag, "Net read error %d", n);
                    break;
                }
                idle_retries = 0;
                size_t written = 0;
                while (written < static_cast<size_t>(n) && !ctx->stop->load()) {
                    size_t w = ctx->ring->Write(net_buf.data() + written,
                                                static_cast<size_t>(n) - written);
                    written += w;
                    if (w == 0) {
                        vTaskDelay(pdMS_TO_TICKS(15));
                    }
                }
            }
            ctx->done.store(true);
            vTaskDelete(nullptr);
        },
        "radio_net", 6144, &net_ctx, 5, nullptr);

    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr) {
        codec->EnableOutput(true);
    }
    const int out_sr = (codec != nullptr) ? codec->output_sample_rate() : 24000;

    std::vector<uint8_t> carry;
    carry.reserve(8192);
    std::vector<uint8_t> chunk(2048);
    std::vector<uint8_t> pcm_bytes(8192);
    std::vector<int16_t> out_pcm;
    bool buffering = true;

    while (!stop_requested_.load()) {
        if (buffering) {
            if (ring.Available() < kPrebufferBytes && !net_ctx.done.load()) {
                vTaskDelay(pdMS_TO_TICKS(30));
                continue;
            }
            buffering = false;
        }

        const size_t got = ring.Read(chunk.data(), chunk.size());
        if (got == 0) {
            if (net_ctx.done.load() && carry.empty()) {
                break;
            }
            buffering = true;
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        carry.insert(carry.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));

        size_t offset = 0;
        while (carry.size() - offset >= 512 && !stop_requested_.load()) {
            esp_audio_simple_dec_raw_t raw = {};
            raw.buffer = carry.data() + offset;
            raw.len = static_cast<uint32_t>(carry.size() - offset);

            esp_audio_simple_dec_out_t out = {};
            out.buffer = pcm_bytes.data();
            out.len = pcm_bytes.size();

            esp_audio_err_t derr = esp_audio_simple_dec_process(decoder, &raw, &out);
            if (raw.consumed > 0) {
                offset += raw.consumed;
            }
            if (derr == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                pcm_bytes.resize(pcm_bytes.size() * 2);
                continue;
            }
            if (derr != ESP_AUDIO_ERR_OK) {
                if (raw.consumed == 0) {
                    offset += 1;
                }
                continue;
            }
            if (raw.consumed == 0 && out.decoded_size == 0) {
                break;
            }

            if (out.decoded_size >= 2 && codec != nullptr &&
                Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
                esp_audio_simple_dec_info_t info = {};
                int in_sr = 44100;
                int ch = 2;
                if (esp_audio_simple_dec_get_info(decoder, &info) == ESP_AUDIO_ERR_OK) {
                    if (info.sample_rate > 0) in_sr = info.sample_rate;
                    if (info.channel > 0) ch = info.channel;
                }
                const int16_t* s16 = reinterpret_cast<const int16_t*>(pcm_bytes.data());
                const size_t frames = out.decoded_size / (sizeof(int16_t) * static_cast<size_t>(ch));
                const size_t target_frames =
                    std::max<size_t>(1, frames * static_cast<size_t>(out_sr) / static_cast<size_t>(in_sr));
                out_pcm.resize(target_frames);
                const float ratio = static_cast<float>(frames) / static_cast<float>(target_frames);
                for (size_t i = 0; i < target_frames; ++i) {
                    const float src_pos = i * ratio;
                    const size_t idx0 = std::min(frames - 1, static_cast<size_t>(src_pos));
                    const size_t idx1 = std::min(frames - 1, idx0 + 1);
                    const float frac = src_pos - static_cast<float>(idx0);
                    int32_t m0 = 0;
                    int32_t m1 = 0;
                    for (int c = 0; c < ch; ++c) {
                        m0 += s16[idx0 * static_cast<size_t>(ch) + static_cast<size_t>(c)];
                        m1 += s16[idx1 * static_cast<size_t>(ch) + static_cast<size_t>(c)];
                    }
                    const float s0 = static_cast<float>(m0) / static_cast<float>(ch);
                    const float s1 = static_cast<float>(m1) / static_cast<float>(ch);
                    out_pcm[i] = static_cast<int16_t>(s0 + (s1 - s0) * frac);
                }
                if (!codec->output_enabled()) {
                    codec->EnableOutput(true);
                }
                codec->OutputData(out_pcm);
            }
        }
        if (offset > 0) {
            carry.erase(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(offset));
        }
    }

    stop_requested_.store(true);
    for (int i = 0; i < 80 && !net_ctx.done.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    esp_audio_simple_dec_close(decoder);
    playing_.store(false);
}
