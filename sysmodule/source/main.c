#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define INNER_HEAP_SIZE          0x80000
#define LITE_THREAD_STACK_SIZE   0x4000

// Switch Lite (Hoag) motherboard notification LED via GPIO bus service.
#define LITE_GPIO_DEVICE_CODE    0x35000065U
#define LITE_GPIO_ACCESS_MODE    3U

// Timing constants.
// 4.0 ms = 250 Hz fixed period (zero strobing, zero frame-skipping) with
// symmetric microsecond-accurate timing on BOTH ON and OFF phases at Core 3
// priority 0x18, and a generous 850 us early-wake margin so there is never a
// step or jitter when crossing between sleep and spin-finish.
#define PWM_PERIOD_NS            4000000ULL     // 4.0 ms = 250 Hz
#define PWM_SPIN_THRESHOLD_NS    1000000ULL     // Pure spin for waits <= 1.0 ms
#define PWM_SLEEP_MARGIN_NS      850000ULL      // Wake 850 us early on longer waits to absorb OS jitter

#define IDLE_SLEEP_NS            50000000ULL    // 50 ms when steady off or 100% solid
#define DARK_ANIM_SLEEP_NS       15000000ULL    // 15 ms during blink off-pause
#define MAIN_LOOP_SLEEP_NS       200000000ULL   // 200 ms config reload poll interval
#define PSM_POLL_INTERVAL_TICKS  5U             // Poll power/screen state every 1.0 s

// Animation durations (seconds / nanoseconds).
#define BOOT_PULSE_SEC           2.2            // Cold boot smooth fade-in and fade-out
#define ENABLE_PULSE_SEC         1.0            // Subtle confirmation pulse when enabled while idle
#define PREVIEW_DURATION_NS      2000000000ULL  // 2.0 s live brightness preview
#define LOW20_PERIOD_SEC         2.4            // Gentle smooth blink at <=20%
#define LOW20_PULSE_SEC          1.0            // 1.0 s smooth pulse + 1.4 s dark pause
#define LOW10_PERIOD_SEC         0.9            // Faster smooth blink at <=10%
#define LOW10_PULSE_SEC          0.6            // 0.6 s smooth pulse + 0.3 s dark pause

// Config defaults & bounds.
#define CONFIG_ROOT_DIR          "sdmc:/config"
#define CONFIG_DIR               "sdmc:/config/notification-led"
#define CONFIG_FILE              "sdmc:/config/notification-led/config.ini"
#define RELOAD_FILE              "sdmc:/config/notification-led/reload"

#define DEFAULT_ENABLED          true
#define DEFAULT_BRIGHTNESS       60
#define MIN_BRIGHTNESS           50
#define MAX_BRIGHTNESS           100

typedef enum {
    LedAnim_Off = 0,
    LedAnim_BootPulse,
    LedAnim_EnablePulse,
    LedAnim_Preview,
    LedAnim_Charging,
    LedAnim_LowBattery20,
    LedAnim_LowBattery10,
} LedAnimMode;

typedef struct {
    bool enabled;
    int brightnessPercent;
    bool chargerConnected;
    bool screenOn;
    u32 batteryPercent;
    bool bootPulsePending;
    bool enablePulsePending;
    u64 previewUntilTick;
    u32 configGeneration;
} SharedLedState;

static bool isLite = false;
static bool lblServiceReady = false;
static bool gpioServiceReady = false;
static volatile bool sysmoduleRunning = true;

static GpioPadSession liteGpioSession;
static bool liteGpioSessionOpen = false;
static int currentGpioLevel = -1; // -1 unknown, 0 low, 1 high

static Mutex stateMutex;
static SharedLedState sharedState;

static Thread liteThread;
static bool liteThreadStarted = false;
static volatile bool liteThreadRunning = false;

#ifdef __cplusplus
extern "C" {
#endif

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

void __libnx_initheap(void) {
    static u8 inner_heap[INNER_HEAP_SIZE];
    extern void* fake_heap_start;
    extern void* fake_heap_end;

    fake_heap_start = inner_heap;
    fake_heap_end = inner_heap + sizeof(inner_heap);
}

void __appInit(void) {
    Result rc = smInitialize();
    if (R_FAILED(rc)) {
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM));
    }

    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        }

        SetSysProductModel model;
        if (R_SUCCEEDED(setsysGetProductModel(&model))) {
            isLite = (model == SetSysProductModel_Hoag);
        }

        setsysExit();
    }

    rc = fsInitialize();
    if (R_FAILED(rc)) {
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));
    }

    rc = psmInitialize();
    if (R_FAILED(rc)) {
        diagAbortWithResult(rc);
    }

    lblServiceReady = R_SUCCEEDED(lblInitialize());

    if (isLite) {
        gpioServiceReady = R_SUCCEEDED(gpioInitialize());
    }

    fsdevMountSdmc();
    smExit();
}

void __appExit(void) {
    sysmoduleRunning = false;

    if (liteThreadStarted) {
        liteThreadRunning = false;
        threadWaitForExit(&liteThread);
        threadClose(&liteThread);
        liteThreadStarted = false;
    }

    if (liteGpioSessionOpen) {
        gpioPadSetValue(&liteGpioSession, GpioValue_Low);
        gpioPadClose(&liteGpioSession);
        liteGpioSessionOpen = false;
    }

    fsdevUnmountAll();

    if (gpioServiceReady) {
        gpioExit();
        gpioServiceReady = false;
    }
    if (lblServiceReady) {
        lblExit();
        lblServiceReady = false;
    }

    psmExit();
    fsExit();
}

#ifdef __cplusplus
}
#endif

static void ensureConfigDir(void) {
    mkdir(CONFIG_ROOT_DIR, 0777);
    mkdir(CONFIG_DIR, 0777);
}

static int clampBrightness(int value) {
    if (value < MIN_BRIGHTNESS) {
        return MIN_BRIGHTNESS;
    }
    if (value > MAX_BRIGHTNESS) {
        return MAX_BRIGHTNESS;
    }
    return value;
}

static void writeDefaultConfig(bool enabled, int brightness) {
    ensureConfigDir();
    FILE* file = fopen(CONFIG_FILE, "w");
    if (!file) {
        return;
    }
    fprintf(file, "enabled=%d\nbrightness=%d\n",
            enabled ? 1 : 0, clampBrightness(brightness));
    fclose(file);
}

static void loadConfigFromFile(bool triggerPreview, bool isStartup) {
    bool enabled = DEFAULT_ENABLED;
    int brightness = DEFAULT_BRIGHTNESS;

    FILE* file = fopen(CONFIG_FILE, "r");
    if (!file) {
        writeDefaultConfig(enabled, brightness);
    } else {
        char line[128];
        while (fgets(line, sizeof(line), file) != NULL) {
            line[strcspn(line, "\r\n")] = '\0';
            if (strncmp(line, "enabled=", 8) == 0) {
                enabled = (atoi(line + 8) != 0);
            } else if (strncmp(line, "brightness=", 11) == 0) {
                brightness = clampBrightness(atoi(line + 11));
            }
        }
        fclose(file);
    }

    u64 nowTick = armGetSystemTick();

    mutexLock(&stateMutex);
    bool wasEnabled = sharedState.enabled;
    sharedState.enabled = enabled;
    sharedState.brightnessPercent = brightness;
    sharedState.configGeneration++;

    if (!enabled) {
        sharedState.bootPulsePending = false;
        sharedState.enablePulsePending = false;
        sharedState.previewUntilTick = 0;
    } else if (isStartup) {
        sharedState.bootPulsePending = true;
    } else {
        if (triggerPreview) {
            sharedState.bootPulsePending = false;
            sharedState.enablePulsePending = false;
            sharedState.previewUntilTick = nowTick + armNsToTicks(PREVIEW_DURATION_NS);
        } else if (!wasEnabled && enabled) {
            if (!sharedState.chargerConnected && sharedState.batteryPercent > 20) {
                sharedState.enablePulsePending = true;
            }
        }
    }
    mutexUnlock(&stateMutex);
}

static void pollSystemStatus(void) {
    PsmChargerType chargerType = PsmChargerType_Unconnected;
    bool chargerConnected = false;
    if (R_SUCCEEDED(psmGetChargerType(&chargerType))) {
        chargerConnected = (chargerType != PsmChargerType_Unconnected);
    }

    u32 batteryPercent = 100;
    bool batteryValid = R_SUCCEEDED(psmGetBatteryChargePercentage(&batteryPercent));

    bool screenOn = true;
    if (lblServiceReady) {
        LblBacklightSwitchStatus blStatus = LblBacklightSwitchStatus_Enabled;
        if (R_SUCCEEDED(lblGetBacklightSwitchStatus(&blStatus))) {
            screenOn = (blStatus == LblBacklightSwitchStatus_Enabled ||
                        blStatus == LblBacklightSwitchStatus_Enabling);
        }
    }

    mutexLock(&stateMutex);
    sharedState.chargerConnected = chargerConnected;
    sharedState.screenOn = screenOn;
    if (batteryValid) {
        sharedState.batteryPercent = batteryPercent;
    }
    mutexUnlock(&stateMutex);
}

static void checkReloadTrigger(void) {
    struct stat st;
    if (stat(RELOAD_FILE, &st) != 0) {
        return;
    }

    bool triggerPreview = false;
    FILE* file = fopen(RELOAD_FILE, "r");
    if (file) {
        int ch = fgetc(file);
        if (ch == 'p' || ch == 'P') {
            triggerPreview = true;
        }
        fclose(file);
    }

    remove(RELOAD_FILE);
    loadConfigFromFile(triggerPreview, false);
}

static Result liteSetGpioLevel(bool on) {
    if (!liteGpioSessionOpen) {
        return KERNELRESULT(InvalidState);
    }

    int target = on ? 1 : 0;
    if (currentGpioLevel == target) {
        return 0;
    }

    Result rc = gpioPadSetValue(&liteGpioSession, on ? GpioValue_High : GpioValue_Low);
    if (R_SUCCEEDED(rc)) {
        currentGpioLevel = target;
    }
    return rc;
}

static bool initLiteBackend(void) {
    if (!gpioServiceReady) {
        return false;
    }

    Result rc = gpioOpenSession2(&liteGpioSession, LITE_GPIO_DEVICE_CODE, LITE_GPIO_ACCESS_MODE);
    if (R_FAILED(rc)) {
        return false;
    }

    rc = gpioPadSetDirection(&liteGpioSession, GpioDirection_Output);
    if (R_FAILED(rc)) {
        gpioPadClose(&liteGpioSession);
        return false;
    }

    rc = gpioPadSetValue(&liteGpioSession, GpioValue_Low);
    if (R_FAILED(rc)) {
        gpioPadClose(&liteGpioSession);
        return false;
    }

    currentGpioLevel = 0;
    liteGpioSessionOpen = true;
    return true;
}

// Perceptually linear breathing curve (exponential-of-cosine, matching human
// logarithmic brightness perception without collapsing into a dead flat bottom
// or jumping abruptly when fading into dark).
static double expBreathWave(double u) {
    if (u <= 0.0 || u >= 1.0) {
        return 0.0;
    }
    // At u=0 -> cos=1 -> s=-1; at u=0.5 -> cos=-1 -> s=+1; at u=1 -> s=-1.
    double s = -cos(2.0 * M_PI * u);
    const double eMin = 0.36787944117144233; // exp(-1)
    const double eMax = 2.71828182845904524; // exp(+1)
    double v = (exp(s) - eMin) / (eMax - eMin);
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;
    return v;
}

// Map user brightness slider (50..100%) onto physical PWM duty [0.25 .. 1.00]
// so steady brightness always stays in the flicker-free upper PWM range.
static double brightnessPercentToMaxDuty(int percent) {
    int clamped = clampBrightness(percent);
    if (clamped >= MAX_BRIGHTNESS) {
        return 1.0;
    }
    double norm = (double)clamped / (double)MAX_BRIGHTNESS;
    return norm * norm;
}

static LedAnimMode resolveTargetMode(const SharedLedState* st, u64 nowTick) {
    if (!st->enabled || !st->screenOn) {
        return LedAnim_Off;
    }

    if (st->previewUntilTick != 0 && nowTick < st->previewUntilTick) {
        return LedAnim_Preview;
    }

    if (st->bootPulsePending) {
        return LedAnim_BootPulse;
    }

    if (st->enablePulsePending) {
        return LedAnim_EnablePulse;
    }

    if (st->chargerConnected) {
        if (st->batteryPercent >= 100) {
            return LedAnim_Off;
        }
        return LedAnim_Charging;
    }

    if (st->batteryPercent <= 10) {
        return LedAnim_LowBattery10;
    }

    if (st->batteryPercent <= 20) {
        return LedAnim_LowBattery20;
    }

    return LedAnim_Off;
}

static void completeOneShot(LedAnimMode mode) {
    mutexLock(&stateMutex);
    if (mode == LedAnim_BootPulse) {
        sharedState.bootPulsePending = false;
    } else if (mode == LedAnim_EnablePulse) {
        sharedState.enablePulsePending = false;
    }
    mutexUnlock(&stateMutex);
}

static double evaluateModeWave(LedAnimMode mode, double elapsedSec, bool* oneShotFinished) {
    *oneShotFinished = false;

    switch (mode) {
        case LedAnim_Off:
            return 0.0;

        case LedAnim_BootPulse:
            if (elapsedSec >= BOOT_PULSE_SEC) {
                *oneShotFinished = true;
                return 0.0;
            }
            return expBreathWave(elapsedSec / BOOT_PULSE_SEC);

        case LedAnim_EnablePulse:
            if (elapsedSec >= ENABLE_PULSE_SEC) {
                *oneShotFinished = true;
                return 0.0;
            }
            return expBreathWave(elapsedSec / ENABLE_PULSE_SEC);

        case LedAnim_Preview:
        case LedAnim_Charging:
            return 1.0;

        case LedAnim_LowBattery20: {
            double phaseSec = fmod(elapsedSec, LOW20_PERIOD_SEC);
            if (phaseSec < LOW20_PULSE_SEC) {
                return expBreathWave(phaseSec / LOW20_PULSE_SEC);
            }
            return 0.0;
        }

        case LedAnim_LowBattery10: {
            double phaseSec = fmod(elapsedSec, LOW10_PERIOD_SEC);
            if (phaseSec < LOW10_PULSE_SEC) {
                return expBreathWave(phaseSec / LOW10_PULSE_SEC);
            }
            return 0.0;
        }

        default:
            return 0.0;
    }
}

static void preciseWaitUntil(u64 targetTick) {
    u64 now = armGetSystemTick();
    if (now >= targetTick) {
        return;
    }

    u64 remainingNs = armTicksToNs(targetTick - now);
    if (remainingNs > PWM_SPIN_THRESHOLD_NS) {
        svcSleepThread(remainingNs - PWM_SLEEP_MARGIN_NS);
    }

    while (armGetSystemTick() < targetTick) {
        __asm__ volatile("yield");
    }
}

static void litePwmStep(double duty, bool steadyIdleAllowed, bool darkPauseAllowed) {
    if (duty < 0.0) {
        duty = 0.0;
    } else if (duty > 1.0) {
        duty = 1.0;
    }

    // Below 0.4% (~16 us on 4 ms) turn cleanly off.
    if (duty <= 0.004) {
        liteSetGpioLevel(false);
        if (steadyIdleAllowed) {
            svcSleepThread(IDLE_SLEEP_NS);
        } else if (darkPauseAllowed) {
            svcSleepThread(DARK_ANIM_SLEEP_NS);
        } else {
            svcSleepThread(PWM_PERIOD_NS);
        }
        return;
    }

    if (duty >= 0.995) {
        liteSetGpioLevel(true);
        svcSleepThread(steadyIdleAllowed ? IDLE_SLEEP_NS : PWM_PERIOD_NS);
        return;
    }

    u64 onNs = (u64)(duty * (double)PWM_PERIOD_NS);
    u64 onTicks = armNsToTicks(onNs);
    u64 periodTicks = armNsToTicks(PWM_PERIOD_NS);

    u64 cycleStart = armGetSystemTick();
    liteSetGpioLevel(true);

    preciseWaitUntil(cycleStart + onTicks);
    liteSetGpioLevel(false);

    preciseWaitUntil(cycleStart + periodTicks);
}

static void liteThreadMain(void* arg) {
    (void)arg;

    LedAnimMode activeMode = LedAnim_Off;
    u64 animStartTick = armGetSystemTick();
    u64 lastFrameTick = animStartTick;
    double currentDuty = 0.0;
    bool blending = false;

    while (liteThreadRunning) {
        u64 nowTick = armGetSystemTick();
        double dtSec = (double)armTicksToNs(nowTick - lastFrameTick) / 1000000000.0;
        if (dtSec < 0.0 || dtSec > 0.25) {
            dtSec = 0.016;
        }
        lastFrameTick = nowTick;

        SharedLedState snap;
        mutexLock(&stateMutex);
        snap = sharedState;
        mutexUnlock(&stateMutex);

        LedAnimMode targetMode = resolveTargetMode(&snap, nowTick);
        if (targetMode != activeMode) {
            activeMode = targetMode;
            animStartTick = nowTick;
            blending = true;
        }

        double elapsedSec = (double)armTicksToNs(nowTick - animStartTick) / 1000000000.0;
        bool oneShotFinished = false;
        double wave = evaluateModeWave(activeMode, elapsedSec, &oneShotFinished);
        if (oneShotFinished) {
            completeOneShot(activeMode);
            wave = 0.0;
        }

        double maxDuty = brightnessPercentToMaxDuty(snap.brightnessPercent);
        double targetDuty = maxDuty * wave;

        if (blending || activeMode == LedAnim_Off || activeMode == LedAnim_Preview || activeMode == LedAnim_Charging) {
            // Smooth exponential-feeling slew in perceptual space (sqrt(duty)).
            double currP = sqrt(currentDuty);
            double targP = sqrt(targetDuty);
            double ratePerSec = (activeMode == LedAnim_Preview) ? 6.0 : 2.8;
            double maxStep = ratePerSec * dtSec;
            double diff = targP - currP;

            if (fabs(diff) <= maxStep || fabs(diff) < 0.004) {
                currentDuty = targetDuty;
                blending = false;
            } else {
                double nextP = currP + ((diff > 0.0) ? maxStep : -maxStep);
                if (nextP < 0.0) nextP = 0.0;
                if (nextP > 1.0) nextP = 1.0;
                currentDuty = nextP * nextP;
            }
        } else {
            currentDuty = targetDuty;
        }

        bool steadyIdleAllowed = (!blending) &&
            (activeMode == LedAnim_Off || activeMode == LedAnim_Charging || activeMode == LedAnim_Preview);
        bool darkPauseAllowed = (!blending) && (wave <= 0.0) &&
            (activeMode == LedAnim_LowBattery20 || activeMode == LedAnim_LowBattery10);

        litePwmStep(currentDuty, steadyIdleAllowed, darkPauseAllowed);
    }

    liteSetGpioLevel(false);
    threadExit();
}

static void startLiteThreadIfNeeded(void) {
    if (!isLite || liteThreadStarted) {
        return;
    }

    if (!initLiteBackend()) {
        return;
    }

    // Priority 0x18 (24) on Core 3: rock-solid microsecond timing without affecting games (Cores 0-2).
    Result rc = threadCreate(&liteThread, liteThreadMain, NULL, NULL, LITE_THREAD_STACK_SIZE, 0x18, 3);
    if (R_FAILED(rc)) {
        return;
    }

    liteThreadRunning = true;
    rc = threadStart(&liteThread);
    if (R_FAILED(rc)) {
        liteThreadRunning = false;
        threadClose(&liteThread);
        return;
    }

    liteThreadStarted = true;
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    ensureConfigDir();

    mutexInit(&stateMutex);
    memset(&sharedState, 0, sizeof(sharedState));
    sharedState.enabled = DEFAULT_ENABLED;
    sharedState.brightnessPercent = DEFAULT_BRIGHTNESS;
    sharedState.screenOn = true;
    sharedState.batteryPercent = 100;

    pollSystemStatus();
    loadConfigFromFile(false, true);
    startLiteThreadIfNeeded();

    u32 tickCounter = 0;
    while (sysmoduleRunning) {
        checkReloadTrigger();

        if (++tickCounter >= PSM_POLL_INTERVAL_TICKS) {
            tickCounter = 0;
            pollSystemStatus();
        }

        svcSleepThread(MAIN_LOOP_SLEEP_NS);
    }

    return 0;
}
