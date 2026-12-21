#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

struct RadioStation {
    std::string name;
    std::string url;
};

class RadioPlayer {
public:
    static RadioPlayer& GetInstance();

    void RegisterMcpTools();

    std::string SearchAndPlay(const std::string& name, const std::string& tag);
    bool PlayUrl(const std::string& station_name, const std::string& url);
    void Stop();
    void PauseForReminder();
    void ResumeAfterReminder();

    bool IsPlaying() const { return playing_.load(); }
    bool IsPausedByReminder() const { return paused_by_reminder_.load(); }
    std::string CurrentStation() const;

private:
    RadioPlayer() = default;
    std::vector<RadioStation> QueryRadioBrowser(const std::string& name, const std::string& tag);
    bool HttpGet(const std::string& url, std::string& out_body);
    void StreamTask();
    static std::string UrlEncode(const std::string& value);

    mutable std::mutex mutex_;
    std::string current_name_;
    std::string current_url_;
    std::atomic<bool> playing_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> paused_by_reminder_{false};
    void* task_handle_ = nullptr;
};
