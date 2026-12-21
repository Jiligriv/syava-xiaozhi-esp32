#include "reminders.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <sstream>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "mcp_server.h"

namespace {
constexpr const char* kTag = "Reminders";
constexpr const char* kNvsNamespace = "reminders";
constexpr const char* kNvsKeyData = "items_json";
constexpr const char* kNvsKeyNextId = "next_id";
constexpr int64_t kMinValidEpoch = 1700000000;
constexpr int64_t kRepeatIntervalSec = 120;
constexpr uint8_t kMaxRepeats = 3;
}  // namespace

ReminderManager& ReminderManager::GetInstance() {
    static ReminderManager instance;
    return instance;
}

void ReminderManager::Initialize(FireCallback on_fire) {
     {
        std::lock_guard<std::mutex> lock(mutex_);
        on_fire_ = std::move(on_fire);
        LoadFromNvs();
    }

    if (timer_handle_ == nullptr) {
        esp_timer_create_args_t args = {};
        args.callback = [](void* arg) {
            static_cast<ReminderManager*>(arg)->Tick();
        };
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "reminder_tick";

        esp_timer_handle_t handle = nullptr;
        ESP_ERROR_CHECK(esp_timer_create(&args, &handle));
        ESP_ERROR_CHECK(esp_timer_start_periodic(handle, 1000000ULL));
        timer_handle_ = handle;
    }
}

void ReminderManager::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.reminder.set",
        "Set a voice reminder after a given number of minutes (1 to 10080).",
        PropertyList({
            Property("minutes", kPropertyTypeInteger, 1, 10080),
            Property("text", kPropertyTypeString),
        }),
        [this](const PropertyList& props) -> ReturnValue {
            int minutes = props["minutes"].value<int>();
            std::string text = props["text"].value<std::string>();
            if (text.empty()) {
                return std::string("Reminder text cannot be empty");
            }
            uint32_t id = AddRelativeMinutes(minutes, text);
            if (id == 0) {
                return std::string("System clock is not synced via NTP yet, try again in a few seconds");
            }
            return std::string("Saved reminder #") + std::to_string(id) +
                   " in " + std::to_string(minutes) + " min: " + text;
        });

    mcp.AddTool(
        "self.reminder.set_time",
        "Set a reminder at local HH:MM time (MSK, UTC+3). Rolls over to tomorrow if time already passed.",
        PropertyList({
            Property("hour", kPropertyTypeInteger, 0, 23),
            Property("minute", kPropertyTypeInteger, 0, 59),
            Property("text", kPropertyTypeString),
        }),
        [this](const PropertyList& props) -> ReturnValue {
            int hour = props["hour"].value<int>();
            int minute = props["minute"].value<int>();
            std::string text = props["text"].value<std::string>();
            if (text.empty()) {
                return std::string("Reminder text cannot be empty");
            }
            uint32_t id = AddAtClockTime(hour, minute, text);
            if (id == 0) {
                return std::string("System clock is not synced via NTP yet, try again in a few seconds");
            }
            return std::string("Scheduled reminder #") + std::to_string(id) +
                   " for " + std::to_string(hour) + ":" +
                   (minute < 10 ? "0" : "") + std::to_string(minute) + ": " + text;
        });

    mcp.AddTool(
        "self.reminder.list",
        "List all active reminders stored on the device.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            auto list = List();
            if (list.empty()) {
                return std::string("No active reminders.");
            }
            int64_t now = static_cast<int64_t>(std::time(nullptr));
            std::ostringstream out;
            for (const auto& item : list) {
                int64_t left_min = std::max<int64_t>(0, (item.due_epoch - now + 59) / 60);
                out << "#" << item.id << " (in " << left_min << " min): " << item.text;
                if (item.awaiting_ack) {
                    out << " [awaiting ack]";
                }
                out << "\n";
            }
            return out.str();
        });

    mcp.AddTool(
        "self.reminder.cancel",
        "Cancel an active reminder by its numeric id.",
        PropertyList({
            Property("id", kPropertyTypeInteger, 1, 1000000),
        }),
        [this](const PropertyList& props) -> ReturnValue {
            uint32_t id = static_cast<uint32_t>(props["id"].value<int>());
            return RemoveById(id);
        });

    mcp.AddTool(
        "self.reminder.pending",
        "Get and clear the text of the reminder that just triggered.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            std::lock_guard<std::mutex> lock(mutex_);
            if (last_fired_text_.empty()) {
                return std::string("No triggered reminder.");
            }
            std::string msg = std::move(last_fired_text_);
            last_fired_text_.clear();
            return msg;
        });

    mcp.AddTool(
        "self.reminder.ack",
        "Acknowledge triggered reminders and stop further repeats.",
        PropertyList(),
        [this](const PropertyList&) -> ReturnValue {
            return AcknowledgePending();
        });
}

uint32_t ReminderManager::AddRelativeMinutes(int minutes, const std::string& text) {
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (now < kMinValidEpoch) {
        ESP_LOGW(kTag, "Clock not synced yet (epoch=%lld)", static_cast<long long>(now));
        return 0;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    ReminderItem item;
    item.id = next_id_++;
    item.due_epoch = now + static_cast<int64_t>(minutes) * 60;
    item.text = text;
    items_.push_back(std::move(item));
    SaveToNvs();
    return items_.back().id;
}

uint32_t ReminderManager::AddAtClockTime(int hour, int minute, const std::string& text) {
    time_t now = std::time(nullptr);
    if (static_cast<int64_t>(now) < kMinValidEpoch) {
        ESP_LOGW(kTag, "Clock not synced yet (epoch=%lld)", static_cast<long long>(now));
        return 0;
    }

    struct tm target = {};
    localtime_r(&now, &target);
    target.tm_hour = hour;
    target.tm_min = minute;
    target.tm_sec = 0;
    time_t due = mktime(&target);
    if (due <= now) {
        due += 86400;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    ReminderItem item;
    item.id = next_id_++;
    item.due_epoch = static_cast<int64_t>(due);
    item.text = text;
    items_.push_back(std::move(item));
    SaveToNvs();
    return items_.back().id;
}

bool ReminderManager::AcknowledgePending() {
    std::lock_guard<std::mutex> lock(mutex_);
    last_fired_text_.clear();
    auto it = std::remove_if(items_.begin(), items_.end(),
                             [](const ReminderItem& item) { return item.awaiting_ack; });
    if (it == items_.end()) {
        return false;
    }
    items_.erase(it, items_.end());
    SaveToNvs();
    return true;
}

bool ReminderManager::RemoveById(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::remove_if(items_.begin(), items_.end(),
                             [id](const ReminderItem& item) { return item.id == id; });
    if (it == items_.end()) {
        return false;
    }
    items_.erase(it, items_.end());
    SaveToNvs();
    return true;
}

std::vector<ReminderItem> ReminderManager::List() {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_;
}

void ReminderManager::Tick() {
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (now < kMinValidEpoch) {
        return;
    }

    std::vector<ReminderItem> due;
    FireCallback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = on_fire_;
        auto it = items_.begin();
        while (it != items_.end()) {
            if (it->due_epoch <= now) {
                due.push_back(*it);
                it->awaiting_ack = true;
                it->repeat_count++;
                if (it->repeat_count >= kMaxRepeats) {
                    it = items_.erase(it);
                } else {
                    it->due_epoch = now + kRepeatIntervalSec;
                    ++it;
                }
            } else {
                ++it;
            }
        }
        if (!due.empty()) {
            for (const auto& fired : due) {
                if (!last_fired_text_.empty()) {
                    last_fired_text_ += "; ";
                }
                last_fired_text_ += fired.text;
            }
            SaveToNvs();
        }
    }

    if (cb) {
        for (const auto& item : due) {
            cb(item);
        }
    }
}

void ReminderManager::LoadFromNvs() {
    items_.clear();
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    uint32_t stored_next = 1;
    if (nvs_get_u32(handle, kNvsKeyNextId, &stored_next) == ESP_OK && stored_next > 0) {
        next_id_ = stored_next;
    }

    size_t len = 0;
    if (nvs_get_str(handle, kNvsKeyData, nullptr, &len) == ESP_OK && len > 1) {
        std::string json(len, '\0');
        if (nvs_get_str(handle, kNvsKeyData, json.data(), &len) == ESP_OK) {
            cJSON* root = cJSON_Parse(json.c_str());
            if (cJSON_IsArray(root)) {
                cJSON* entry = nullptr;
                cJSON_ArrayForEach(entry, root) {
                    cJSON* j_id = cJSON_GetObjectItem(entry, "id");
                    cJSON* j_due = cJSON_GetObjectItem(entry, "due");
                    cJSON* j_text = cJSON_GetObjectItem(entry, "text");
                    if (cJSON_IsNumber(j_id) && cJSON_IsNumber(j_due) && cJSON_IsString(j_text)) {
                        ReminderItem item;
                        item.id = static_cast<uint32_t>(j_id->valuedouble);
                        item.due_epoch = static_cast<int64_t>(j_due->valuedouble);
                        item.text = j_text->valuestring;
                        cJSON* j_ack = cJSON_GetObjectItem(entry, "ack");
                        cJSON* j_rep = cJSON_GetObjectItem(entry, "rep");
                        if (cJSON_IsBool(j_ack)) {
                            item.awaiting_ack = cJSON_IsTrue(j_ack);
                        }
                        if (cJSON_IsNumber(j_rep)) {
                            item.repeat_count = static_cast<uint8_t>(j_rep->valuedouble);
                        }
                        next_id_ = std::max(next_id_, item.id + 1);
                        items_.push_back(std::move(item));
                    }
                }
            }
            cJSON_Delete(root);
        }
    }
    nvs_close(handle);
}

void ReminderManager::SaveToNvs() {
    cJSON* root = cJSON_CreateArray();
    for (const auto& item : items_) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "id", static_cast<double>(item.id));
        cJSON_AddNumberToObject(obj, "due", static_cast<double>(item.due_epoch));
        cJSON_AddStringToObject(obj, "text", item.text.c_str());
        cJSON_AddBoolToObject(obj, "ack", item.awaiting_ack);
        cJSON_AddNumberToObject(obj, "rep", static_cast<double>(item.repeat_count));
        cJSON_AddItemToArray(root, obj);
    }
    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) {
        return;
    }

    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_set_u32(handle, kNvsKeyNextId, next_id_);
        nvs_set_str(handle, kNvsKeyData, printed);
        nvs_commit(handle);
        nvs_close(handle);
    }
    cJSON_free(printed);
}
