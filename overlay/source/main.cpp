#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>

namespace {

constexpr u64 kSysmoduleTitleId = 0x0100000000000895ULL;

constexpr const char* kConfigRootDir = "sdmc:/config";
constexpr const char* kConfigDir     = "sdmc:/config/notification-led";
constexpr const char* kConfigFile    = "sdmc:/config/notification-led/config.ini";
constexpr const char* kReloadFile    = "sdmc:/config/notification-led/reload";

constexpr bool kDefaultEnabled       = true;
constexpr int  kDefaultBrightness    = 60;
constexpr int  kMinBrightness        = 50;
constexpr int  kMaxBrightness        = 100;
constexpr int  kBrightnessStep       = 5;
constexpr int  kNumSteps             = (kMaxBrightness - kMinBrightness) / kBrightnessStep; // 10 intervals (11 values)

constexpr u64 kWriteDebounceNs    = 80000000ULL;  // 80 ms
constexpr u64 kStatusRefreshNs    = 500000000ULL; // 500 ms

bool g_psmInitialized = false;
class NotificationLedGui;
NotificationLedGui* g_activeGui = nullptr;

int clampBrightness(int value) {
    if (value < kMinBrightness) return kMinBrightness;
    if (value > kMaxBrightness) return kMaxBrightness;
    int snapped = ((value + (kBrightnessStep / 2)) / kBrightnessStep) * kBrightnessStep;
    return std::clamp(snapped, kMinBrightness, kMaxBrightness);
}

void ensureConfigDir() {
    mkdir(kConfigRootDir, 0777);
    mkdir(kConfigDir, 0777);
}

struct LedConfig {
    bool enabled = kDefaultEnabled;
    int brightness = kDefaultBrightness;
};

LedConfig loadConfig() {
    LedConfig cfg;
    FILE* file = std::fopen(kConfigFile, "r");
    if (!file) {
        return cfg;
    }

    char line[128];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        line[std::strcspn(line, "\r\n")] = '\0';
        if (std::strncmp(line, "enabled=", 8) == 0) {
            cfg.enabled = (std::atoi(line + 8) != 0);
        } else if (std::strncmp(line, "brightness=", 11) == 0) {
            cfg.brightness = clampBrightness(std::atoi(line + 11));
        }
    }
    std::fclose(file);
    return cfg;
}

void saveConfigAndNotify(const LedConfig& cfg, bool triggerPreview) {
    ensureConfigDir();

    FILE* file = std::fopen(kConfigFile, "w");
    if (file) {
        std::fprintf(file, "enabled=%d\nbrightness=%d\n",
                     cfg.enabled ? 1 : 0, clampBrightness(cfg.brightness));
        std::fclose(file);
    }

    FILE* reload = std::fopen(kReloadFile, "w");
    if (reload) {
        std::fputc(triggerPreview ? 'p' : '1', reload);
        std::fclose(reload);
    }
}

bool isSysmoduleRunning() {
    u64 pid = 0;
    return R_SUCCEEDED(pmdmntGetProcessId(&pid, kSysmoduleTitleId)) && pid != 0;
}

class BrightnessTrackBar : public tsl::elm::TrackBar {
public:
    explicit BrightnessTrackBar(u8 initialPercent)
        : TrackBar("\u2600") {
        setProgress(initialPercent);
    }

    virtual ~BrightnessTrackBar() = default;

    virtual bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState& touchPos,
                             HidAnalogStickState leftJoyStick, HidAnalogStickState rightJoyStick) override {
        (void)keysDown;
        (void)touchPos;
        (void)leftJoyStick;
        (void)rightJoyStick;

        if ((keysHeld & HidNpadButton_AnyLeft) && (keysHeld & HidNpadButton_AnyRight)) {
            m_repeatTick = 0;
            return true;
        }

        if (keysHeld & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) {
            if (m_repeatTick == 0 || (m_repeatTick > 18 && (m_repeatTick % 3) == 0)) {
                int nextPercent = m_percent;
                if (keysHeld & HidNpadButton_AnyLeft) {
                    nextPercent = std::max(kMinBrightness, m_percent - kBrightnessStep);
                } else if (keysHeld & HidNpadButton_AnyRight) {
                    nextPercent = std::min(kMaxBrightness, m_percent + kBrightnessStep);
                }

                if (nextPercent != m_percent) {
                    setProgress(static_cast<u8>(nextPercent));
                    this->m_valueChangedListener(static_cast<u8>(m_percent));
                }
            }
            m_repeatTick++;
            return true;
        }

        m_repeatTick = 0;
        return false;
    }

    virtual bool onTouch(tsl::elm::TouchEvent event, s32 currX, s32 currY,
                         s32 prevX, s32 prevY, s32 initialX, s32 initialY) override {
        (void)prevX;
        (void)prevY;

        if (event == tsl::elm::TouchEvent::Release) {
            this->m_interactionLocked = false;
            return false;
        }

        if (!this->m_interactionLocked && this->inBounds(initialX, initialY)) {
            if (currY > this->getTopBound() && currY < this->getBottomBound()) {
                float trackWidth = static_cast<float>(this->getWidth() - 95);
                if (trackWidth <= 0.0f) {
                    return true;
                }

                float ratio = static_cast<float>(currX - (this->getX() + 60)) / trackWidth;
                ratio = std::clamp(ratio, 0.0f, 1.0f);

                int stepIndex = static_cast<int>(std::lround(ratio * static_cast<float>(kNumSteps)));
                stepIndex = std::clamp(stepIndex, 0, kNumSteps);
                int nextPercent = kMinBrightness + stepIndex * kBrightnessStep;

                if (nextPercent != m_percent) {
                    setProgress(static_cast<u8>(nextPercent));
                    this->m_valueChangedListener(static_cast<u8>(m_percent));
                }
                return true;
            }
        } else {
            this->m_interactionLocked = true;
        }

        return false;
    }

    virtual void draw(tsl::gfx::Renderer* renderer) override {
        std::string label = "Brightness: " + std::to_string(m_percent) + "%";
        auto [textWidth, textHeight] = renderer->drawString(
            label.c_str(), false, 0, 0, 16, tsl::style::color::ColorTransparent);
        (void)textHeight;

        s32 centerX = (this->getX() + 60) + (this->getWidth() - 95) / 2;
        renderer->drawString(label.c_str(), false, centerX - static_cast<s32>(textWidth / 2),
                             this->getY() + 20, 16, a(tsl::style::color::ColorText));

        TrackBar::draw(renderer);
    }

    virtual inline u8 getProgress() override {
        return static_cast<u8>(m_percent);
    }

    virtual void setProgress(u8 value) override {
        m_percent = clampBrightness(static_cast<int>(value));
        int stepIndex = (m_percent - kMinBrightness) / kBrightnessStep;
        this->m_value = static_cast<s16>((stepIndex * 100 + (kNumSteps / 2)) / kNumSteps);
    }

private:
    int m_percent = kDefaultBrightness;
    u32 m_repeatTick = 0;
};

class NotificationLedGui : public tsl::Gui {
public:
    NotificationLedGui() {
        g_activeGui = this;
        m_config = loadConfig();
        refreshStatus();
    }

    virtual ~NotificationLedGui() {
        flushPendingSave();
        if (g_activeGui == this) {
            g_activeGui = nullptr;
        }
    }

    void flushPendingSave() {
        if (m_pendingPreviewSave) {
            saveConfigAndNotify(m_config, true);
            m_pendingPreviewSave = false;
            m_lastWriteTick = armGetSystemTick();
        }
    }

    void refreshStatus() {
        m_sysmoduleActive = isSysmoduleRunning();
        m_chargerConnected = false;
        m_batteryValid = false;

        if (g_psmInitialized) {
            PsmChargerType chargerType = PsmChargerType_Unconnected;
            if (R_SUCCEEDED(psmGetChargerType(&chargerType))) {
                m_chargerConnected = (chargerType != PsmChargerType_Unconnected);
            }

            u32 charge = 0;
            if (R_SUCCEEDED(psmGetBatteryChargePercentage(&charge))) {
                m_batteryPercent = charge;
                m_batteryValid = true;
            }
        }

        m_lastStatusTick = armGetSystemTick();
    }

    std::string buildStateSummary() const {
        if (!m_config.enabled) {
            return "Disabled";
        }
        if (!m_sysmoduleActive) {
            return "Waiting for sysmodule";
        }
        if (m_chargerConnected) {
            if (m_batteryValid && m_batteryPercent >= 100) {
                return "Charged 100% (Off)";
            }
            return "Charging (Solid)";
        }
        if (m_batteryValid) {
            if (m_batteryPercent <= 10) {
                return "Critical <=10% (Fast blink)";
            }
            if (m_batteryPercent <= 20) {
                return "Low <=20% (Slow blink)";
            }
        }
        return "Idle (Off)";
    }

    virtual tsl::elm::Element* createUI() override {
        auto* frame = new tsl::elm::OverlayFrame("Notification LED", "v1.0");
        auto* list = new tsl::elm::List();

        list->addItem(new tsl::elm::CategoryHeader("Settings"));

        auto* enableToggle = new tsl::elm::ToggleListItem("Enabled", m_config.enabled, "On", "Off");
        enableToggle->setStateChangedListener([this](bool state) {
            m_config.enabled = state;
            m_pendingPreviewSave = false;
            saveConfigAndNotify(m_config, false);
            m_lastWriteTick = armGetSystemTick();
        });
        list->addItem(enableToggle);

        auto* brightnessBar = new BrightnessTrackBar(static_cast<u8>(m_config.brightness));
        brightnessBar->setValueChangedListener([this](u8 value) {
            m_config.brightness = clampBrightness(static_cast<int>(value));
            m_pendingPreviewSave = true;
        });
        list->addItem(brightnessBar);

        list->addItem(new tsl::elm::CategoryHeader("Status"));

        auto* statusDrawer = new tsl::elm::CustomDrawer(
            [this](tsl::gfx::Renderer* renderer, s32 x, s32 y, s32 w, s32 h) {
                (void)w;
                (void)h;

                const tsl::Color textCol = renderer->a(tsl::style::color::ColorText);
                const tsl::Color descCol = renderer->a(tsl::style::color::ColorDescription);
                const tsl::Color okCol   = renderer->a(tsl::style::color::ColorHighlight);
                const tsl::Color warnCol = renderer->a(tsl::Color{ 0xF, 0x7, 0x3, 0xF });

                renderer->drawString("Sysmodule:", false, x + 15, y + 28, 18, textCol);
                if (m_sysmoduleActive) {
                    renderer->drawString("Active", false, x + 135, y + 28, 18, okCol);
                } else {
                    renderer->drawString("Not running (reboot)", false, x + 135, y + 28, 18, warnCol);
                }

                std::string batteryLine = "Battery: ";
                if (m_batteryValid) {
                    batteryLine += std::to_string(m_batteryPercent) + "%";
                    if (m_chargerConnected) {
                        batteryLine += " (Plugged in)";
                    }
                } else {
                    batteryLine += "N/A";
                }
                renderer->drawString(batteryLine.c_str(), false, x + 15, y + 58, 18, textCol);

                std::string ledLine = "LED: " + buildStateSummary();
                renderer->drawString(ledLine.c_str(), false, x + 15, y + 88, 18, descCol);

                renderer->drawString("Boot: smooth fade in/out", false, x + 15, y + 126, 15, descCol);
                renderer->drawString("Charge: solid, turns off at 100%", false, x + 15, y + 148, 15, descCol);
                renderer->drawString("Battery: <=20% slow, <=10% fast blink", false, x + 15, y + 170, 15, descCol);
            });
        list->addItem(statusDrawer, 190);

        frame->setContent(list);
        return frame;
    }

    virtual void update() override {
        u64 now = armGetSystemTick();

        if (m_pendingPreviewSave && (m_lastWriteTick == 0 || armTicksToNs(now - m_lastWriteTick) >= kWriteDebounceNs)) {
            saveConfigAndNotify(m_config, true);
            m_pendingPreviewSave = false;
            m_lastWriteTick = now;
        }

        if (armTicksToNs(now - m_lastStatusTick) >= kStatusRefreshNs) {
            refreshStatus();
        }
    }

private:
    LedConfig m_config;
    bool m_pendingPreviewSave = false;
    u64 m_lastWriteTick = 0;

    bool m_sysmoduleActive = false;
    bool m_chargerConnected = false;
    bool m_batteryValid = false;
    u32 m_batteryPercent = 0;
    u64 m_lastStatusTick = 0;
};

class NotificationLedOverlay : public tsl::Overlay {
public:
    virtual void initServices() override {
        fsdevMountSdmc();
        g_psmInitialized = R_SUCCEEDED(psmInitialize());
    }

    virtual void exitServices() override {
        if (g_psmInitialized) {
            psmExit();
            g_psmInitialized = false;
        }
        fsdevUnmountDevice("sdmc");
    }

    virtual void onShow() override {
        if (g_activeGui) {
            g_activeGui->refreshStatus();
        }
    }
    virtual void onHide() override {
        if (g_activeGui) {
            g_activeGui->flushPendingSave();
        }
    }

    virtual std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<NotificationLedGui>();
    }
};

} // namespace

int main(int argc, char** argv) {
    return tsl::loop<NotificationLedOverlay>(argc, argv);
}
