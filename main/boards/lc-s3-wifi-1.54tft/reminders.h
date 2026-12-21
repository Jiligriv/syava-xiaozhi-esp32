#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct ReminderItem {
    uint32_t id = 0;
    int64_t due_epoch = 0;
    std::string text;
    bool awaiting_ack = false;
    uint8_t repeat_count = 0;
};

class ReminderManager {
public:
    using FireCallback = std::function<void(const ReminderItem&)>;

    static ReminderManager& GetInstance();

    void Initialize(FireCallback on_fire);
    void RegisterMcpTools();

    uint32_t AddRelativeMinutes(int minutes, const std::string& text);
    uint32_t AddAtClockTime(int hour, int minute, const std::string& text);
    bool AcknowledgePending();
    bool RemoveById(uint32_t id);
    std::vector<ReminderItem> List();

private:
    ReminderManager() = default;
    void LoadFromNvs();
    void SaveToNvs();
    void Tick();

    std::mutex mutex_;
    std::vector<ReminderItem> items_;
    uint32_t next_id_ = 1;
    std::string last_fired_text_;
    FireCallback on_fire_;
    void* timer_handle_ = nullptr;
};
