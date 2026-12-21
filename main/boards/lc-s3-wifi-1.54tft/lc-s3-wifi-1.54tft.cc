#include "application.h"
#include "reminders.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "display/lcd_display.h"
#include "led/single_led.h"
#include "system_reset.h"
#include "wifi_board.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "radio_player.h"
#include <cmath>
#include <esp_random.h>
#include <lvgl.h>
#include <nvs.h>
#include "mcp_server.h"

#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <wifi_manager.h>
#include "power_manager.h"
#include "power_save_timer.h"

#define TAG "lc-s3-wifi-1.54tft"

class lc_s3_wifi_1_54tft : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Button volume_up_button_;
    Button volume_down_button_;
    Button boot_button_;
    PowerManager* power_manager_;
    PowerSaveTimer* power_save_timer_;
    Display* display_;
    esp_lcd_panel_io_handle_t panel_io = nullptr;
    esp_lcd_panel_handle_t panel = nullptr;
    bool stars_enabled_ = true;
    std::vector<lv_obj_t*> star_objs_;
    lv_timer_t* star_timer_ = nullptr;


    // 电源管理初始化
    void InitializePowerManager() {
        power_manager_ = new PowerManager(GPIO_NUM_38);
        power_manager_->OnChargingStatusChanged([this](bool is_charging) {
            if (is_charging) {
                power_save_timer_->SetEnabled(false);
            } else {
                power_save_timer_->SetEnabled(true);
            }
        });
    }

    void InitializePowerSaveTimer() {
        power_save_timer_ = new PowerSaveTimer(-1, 60, -1);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(1);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->OnShutdownRequest([this]() {
            ESP_LOGI(TAG, "Shutting down");
            esp_lcd_panel_disp_on_off(panel, false);  // 关闭显示
            esp_deep_sleep_start();
        });
        power_save_timer_->SetEnabled(true);
    }

    // i2c初始化，音频ES8311
    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags =
                {
                    .enable_internal_pullup = 1,
                },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    // SPI初始化，显示屏
    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_GPIO;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_CLK_GPIO;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    // 按钮初始化
    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            ReminderManager::GetInstance().AcknowledgePending();
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting &&
                !WifiManager::GetInstance().IsConnected()) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });

        boot_button_.OnLongPress(
            [this]() { Application::GetInstance().Schedule([this]() { EnterWifiConfigMode(); }); });

        volume_up_button_.OnClick([this]() {
            power_save_timer_->WakeUp();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            power_save_timer_->WakeUp();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            power_save_timer_->WakeUp();
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    // 显示屏初始化
    void InitializeDisplay() {
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_GPIO;
        io_config.dc_gpio_num = DISPLAY_DC_GPIO;
        io_config.spi_mode = DISPLAY_SPI_MODE;
        io_config.pclk_hz = DISPLAY_SPI_SCLK_HZ;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片
        ESP_LOGD(TAG, "Install LCD driver");

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = DISPLAY_RST_GPIO;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_disp_on_off(panel, true);
        display_ = new SpiLcdDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                     DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                     DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeTools() {
        auto& reminders = ReminderManager::GetInstance();
        reminders.Initialize([this](const ReminderItem& item) {
            Application::GetInstance().Schedule([this, item]() {
                RadioPlayer::GetInstance().PauseForReminder();
                if (power_save_timer_ != nullptr) {
                    power_save_timer_->WakeUp();
                }
                if (auto* codec = GetAudioCodec()) {
                    if (codec->output_volume() < 75) {
                        codec->SetOutputVolume(75);
                    }
                }
                auto& app = Application::GetInstance();
                app.PlaySound(Lang::Sounds::OGG_POPUP);
                if (auto* display = GetDisplay()) {
                    display->SetEmotion("surprised");
                    display->SetChatMessage("system", item.text.c_str());
                }
                app.SpeakText("reminder");
            });
        });
        reminders.RegisterMcpTools();
        RadioPlayer::GetInstance().RegisterMcpTools();

        McpServer::GetInstance().AddTool(
            "self.screen.stars",
            "Show or hide animated star border around the screen edges.",
            PropertyList({
                Property("enabled", kPropertyTypeBoolean),
            }),
            [this](const PropertyList& props) -> ReturnValue {
                const bool enabled = props["enabled"].value<bool>();
                Application::GetInstance().Schedule([this, enabled]() {
                    SetStarsEnabled(enabled);
                });
                return std::string(enabled ? "Star border enabled." : "Star border disabled.");
            });
        
    }

    static bool LoadStarsEnabled() {
        nvs_handle_t handle = 0;
        if (nvs_open("ui_prefs", NVS_READONLY, &handle) != ESP_OK) {
            return true;
        }
        uint8_t val = 1;
        nvs_get_u8(handle, "stars_en", &val);
        nvs_close(handle);
        return val != 0;
    }

    static void SaveStarsEnabled(bool enabled) {
        nvs_handle_t handle = 0;
        if (nvs_open("ui_prefs", NVS_READWRITE, &handle) == ESP_OK) {
            nvs_set_u8(handle, "stars_en", enabled ? 1 : 0);
            nvs_commit(handle);
            nvs_close(handle);
        }
    }

    void SetStarsEnabled(bool enabled) {
        auto* display = GetDisplay();
        if (display == nullptr) {
            return;
        }
        SaveStarsEnabled(enabled);
        stars_enabled_ = enabled;
        DisplayLockGuard lock(display);
        for (lv_obj_t* dot : star_objs_) {
            if (dot == nullptr) {
                continue;
            }
            if (enabled) {
                lv_obj_remove_flag(dot, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (star_timer_ != nullptr) {
            if (enabled) {
                lv_timer_resume(star_timer_);
            } else {
                lv_timer_pause(star_timer_);
            }
        }
    }

    void StartStarfieldBackground() {
        auto* display = GetDisplay();
        if (display == nullptr) {
            return;
        }
        struct Star {
            lv_obj_t* obj = nullptr;
            float phase = 0.0f;
            float speed = 0.08f;
            bool respawned = false;
        };
        static std::vector<Star> s_stars;
        DisplayLockGuard lock(display);
        lv_obj_t* layer = lv_layer_top();
        if (layer == nullptr || !s_stars.empty()) {
            return;
        }

        static auto random_border_pos = [](lv_coord_t& x, lv_coord_t& y) {
            constexpr int kMargin = 24;
            constexpr int kMax = 236;
            const uint32_t side = esp_random() % 4;
            if (side == 0) {
                x = static_cast<lv_coord_t>(esp_random() % kMax);
                y = static_cast<lv_coord_t>(esp_random() % kMargin);
            } else if (side == 1) {
                x = static_cast<lv_coord_t>(esp_random() % kMax);
                y = static_cast<lv_coord_t>(kMax - kMargin + (esp_random() % kMargin));
            } else if (side == 2) {
                x = static_cast<lv_coord_t>(esp_random() % kMargin);
                y = static_cast<lv_coord_t>(esp_random() % kMax);
            } else {
                x = static_cast<lv_coord_t>(kMax - kMargin + (esp_random() % kMargin));
                y = static_cast<lv_coord_t>(esp_random() % kMax);
            }
        };

        const lv_color_t palette[] = {
            lv_color_hex(0xE53935),  // красный
            lv_color_hex(0x1E88E5),  // синий
            lv_color_hex(0xFB8C00),  // оранжевый
        };

        stars_enabled_ = LoadStarsEnabled();
        s_stars.reserve(24);
        star_objs_.reserve(24);
        for (int i = 0; i < 24; ++i) {
            lv_obj_t* dot = lv_obj_create(layer);
            lv_obj_remove_style_all(dot);
            const int sz = (i % 4 == 0) ? 4 : 3;
            lv_obj_set_size(dot, sz, sz);
            lv_coord_t x = 0;
            lv_coord_t y = 0;
            random_border_pos(x, y);
            lv_obj_set_pos(dot, x, y);
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(dot, palette[i % 3], 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_50, 0);
            lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
            if (!stars_enabled_) {
                lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            }

            Star st;
            st.obj = dot;
            st.phase = static_cast<float>(esp_random() % 628) / 100.0f;
            st.speed = 0.06f + static_cast<float>(esp_random() % 10) * 0.015f;
            s_stars.push_back(st);
            star_objs_.push_back(dot);
        }

        star_timer_ = lv_timer_create(
            [](lv_timer_t*) {
                for (auto& st : s_stars) {
                    if (st.obj == nullptr) {
                        continue;
                    }
                    st.phase += st.speed;
                    const float wave = 0.5f + 0.5f * std::sin(st.phase);
                    if (wave < 0.06f && !st.respawned) {
                        lv_coord_t x = 0;
                        lv_coord_t y = 0;
                        random_border_pos(x, y);
                        lv_obj_set_pos(st.obj, x, y);
                        st.respawned = true;
                    } else if (wave > 0.25f) {
                        st.respawned = false;
                    }
                    const lv_opa_t opa = static_cast<lv_opa_t>(10 + wave * 235.0f);
                    lv_obj_set_style_bg_opa(st.obj, opa, 0);
                }
            },
            90, nullptr);
        if (!stars_enabled_ && star_timer_ != nullptr) {
            lv_timer_pause(star_timer_);
        }
    }

public:
    // 构造函数
    lc_s3_wifi_1_54tft()
        : volume_up_button_(VOLUME_UP_BUTTON_GPIO),
          volume_down_button_(VOLUME_DOWN_BUTTON_GPIO),
          boot_button_(BOOT_BUTTON_GPIO) {
        InitializePowerManager();
        InitializePowerSaveTimer();
        InitializeI2c();
        InitializeSpi();
        InitializeDisplay();
        StartStarfieldBackground();
        InitializeButtons();
        InitializeTools();
        GetBacklight()->RestoreBrightness();
    }

    // 获取音频编码器
    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return display_; }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool last_discharging = false;
        charging = power_manager_->IsCharging();
        discharging = power_manager_->IsDischarging();
        if (discharging != last_discharging) {
            power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }
        level = power_manager_->GetBatteryLevel();
        return true;
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }

    virtual Led* GetLed() override {
        static SingleLed led(BUILTIN_LED_GPIO);
        return &led;
    }
};

DECLARE_BOARD(lc_s3_wifi_1_54tft);
