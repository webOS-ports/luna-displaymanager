/* @@@LICENSE
*
*      Copyright (c) 2008-2013 LG Electronics, Inc.
*      Copyright (c) 2026 Herman van Hazendonk <github.com@herrie.org>
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*
* LICENSE@@@ */




#ifndef DISPLAYMANAGER_H
#define DISPLAYMANAGER_H

#include "Common.h"

#include "Timer.h"
#include "Mutex.h"
#include "Event.h"
#include "sptr.h"
#include "AmbientLightSensor.h"
#include "DisplayStates.h"
#include "SuspendBlocker.h"

#include <QEvent>
#include <QObject>
#include <QProximitySensor>

#include <luna-service2/lunaservice.h>

#include <vector>

#define DISPLAY_LOCK_SCREEN   1
#define DISPLAY_UNLOCK_SCREEN 2
#define DISPLAY_NIGHT_SCREEN  3
#define DISPLAY_DOCK_SCREEN     4

#define DISPLAY_EXIT_NIGHT_STAND_MODE   1001

#define DISPLAY_SIGNAL_OFF 2001
#define DISPLAY_SIGNAL_ON  2002
#define DISPLAY_SIGNAL_DIM 2003
#define DISPLAY_SIGNAL_DOCK 2004
#define DISPLAY_SIGNAL_OFF_ON_CALL 2005

#define DISPLAY_ALERT_GENERIC_ACTIVATED     1
#define DISPLAY_ALERT_PHONECALL_ACTIVATED   2
#define DISPLAY_ALERT_GENERIC_DEACTIVATED   3
#define DISPLAY_ALERT_PHONECALL_DEACTIVATED 4

#define DISPLAY_BANNER_ACTIVATED            5
#define DISPLAY_BANNER_DEACTIVATED          6

#define DISPLAY_ALERT_CANCEL                7

#define ACTIVE_MESSAGE_PATTERN_SIZE         6

#define DISPLAY_EVENT_REQUEST     0
#define DISPLAY_EVENT_ON          1
#define DISPLAY_EVENT_DIMMED      2
#define DISPLAY_EVENT_OFF         3
#define DISPLAY_EVENT_TIMEOUTS    4
#define DISPLAY_EVENT_PUSH_DNAST  5
#define DISPLAY_EVENT_POP_DNAST   6
#define DISPLAY_EVENT_ACTIVE      7
#define DISPLAY_EVENT_INACTIVE    8
#define DISPLAY_EVENT_DOCKMODE    9
#define DISPLAY_EVENT_GLANCE_TICK 10

#define CHARGER_NONE              0
#define CHARGER_USB               1
#define CHARGER_INDUCTIVE         (1 << 1)

#define DISPLAY_EVENT_NONE                           100
#define DISPLAY_EVENT_SLIDER_LOCKED                  101
#define DISPLAY_EVENT_SLIDER_UNLOCKED                102
#define DISPLAY_EVENT_POWER_BUTTON_UP                103
#define DISPLAY_EVENT_POWER_BUTTON_DOWN              104
#define DISPLAY_EVENT_INDUCTIVE_CHARGER_DISCONNECTED 105
#define DISPLAY_EVENT_INDUCTIVE_CHARGER_CONNECTED    106
#define DISPLAY_EVENT_USB_CHARGER_DISCONNECTED       107
#define DISPLAY_EVENT_USB_CHARGER_CONNECTED          108
#define DISPLAY_EVENT_ALS_REGION_CHANGED             109
#define DISPLAY_EVENT_ENTER_EMERGENCY_MODE           110
#define DISPLAY_EVENT_EXIT_EMERGENCY_MODE            111
#define DISPLAY_EVENT_PROXIMITY_ON                   112
#define DISPLAY_EVENT_PROXIMITY_OFF                  113
#define DISPLAY_EVENT_ON_CALL                        114
#define DISPLAY_EVENT_OFF_CALL                       115
#define DISPLAY_EVENT_HOME_BUTTON_UP                 116

class DisplayManager : public QObject
{
    Q_OBJECT

public:

    DisplayManager();
    static DisplayManager* instance ();

    virtual ~DisplayManager();
    GMainLoop* mainLoop();

    void handlePowerKey(bool pressed);

    void handleDisplayEvent(DisplayEvent event);
    void handleTouchEvent();
    void handleWakeGesture();

    /*! \brief The user did something that should keep the display awake.
     *
     * Undims, and restarts the inactivity timer. Deliberately does not wake a
     * display that is off: a keyboard in a pocket would then hold the device
     * awake indefinitely, which is why legacy gated even the home key on a
     * preference.
     */
    void handleUserActivity();

    /* The user has taken the display over from an alert or banner that lit
     * it: what that alert would hand the display back to no longer applies.
     * See the definition. */
    void userTookDisplay();

    void wakeupDevice(const char *reason);

    /* True when the last resume was caused by the power key rather than by a
     * timer or the modem - see the implementation for why that has to be asked
     * of the kernel rather than inferred from the key event. */
    static bool wokeOnPowerKey();
    static void notePowerKeyIrqCount();

    bool alert (int state);
    uint32_t getCoreNaviBrightness();

    // service notifications for services used
    static bool powerdServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);
    static bool batteryServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);
    static bool audiodServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);
    static bool keysServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);
    static bool authServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);
    static bool hiddServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);
    static bool bootMgrServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);

    // luna-service methods
    static bool controlSetState(LSHandle *sh, LSMessage *message, void *ctx);
    static bool cancelSubscription(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlStatus(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlGlanceDrawn(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlGetProperty(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlSetProperty(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlCallStatus(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlLockStatus(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlSetLockStatus(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlAlert(LSHandle *sh, LSMessage *message, void *ctx);
    static bool controlNotifyUserActivity(LSHandle *sh, LSMessage *message, void *ctx);

    // service callbacks
    static bool timeoutCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool connectedOnCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool batteryCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool chargerCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool usbDockCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool sliderCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool audiodCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static void powerdCallback (void);
    static bool bootStatusCallback(LSHandle *sh, LSMessage *message, void *ctx);

    static void getBearingInfo(double& latitude, double& longitude);
    static void setBearingInfo(double latitude, double longitude);

    bool pushDNAST (const char *id);
    bool popDNAST (const char *id);
    void updateChargerDNAST ();
    void requestPowerStatus (LSHandle *sh);
    void rearmInactivityTimer ();
    bool updateState (int eventType);
    bool cancelLockTimer();
    void setActiveTouchpanel (bool enable);
    void setAlsDisabled (bool disable);

    bool updateNyxWithLocation(double latitude, double longitude);

    bool isOn() const;
    bool isUSBCharging() const;
    bool isOnCall() const;
    bool isSliderOpen() const;
    bool isDNAST() const;
    bool isOnPuck() const;
    bool hasSlider() const;
    bool isProximityActivated() const;
    bool isLocked() const;
    bool isBacklightOn() const;
    bool isDisplayOn() const;
    bool isTouchpanelOn() const;
    bool isDemo() const;
    bool isBootFinished() const;

    const std::string& puckId() const;

    int dimTimeout() const;
    int offTimeout() const;
    int lockedOffTimeout() const;
    int lastEvent() const;
    int lastUserEvent() const;
    int lastInternalEvent() const;

    bool setMaximumBrightness (int maxBrightness, bool save=true);
    bool setTapToWake (bool enable, bool save=true);
    bool setGlance (bool enable, bool save=true);
    bool setGlanceTimeout (int seconds, bool save=true);
    int  getMaximumBrightness () { return m_maxBrightness; }

    void unlock();
    void lock();

    bool dock();
    bool undock();

    bool allowSuspend();
    void setSuspended (bool suspended);

    static void forceVsyncOff(bool forceNoVsync);
    static bool isVsyncOff();

private:
    static DisplayManager* m_instance;
    static bool            s_forceVsyncDisable;
    static bool            s_vsyncEnabled;
    static double           s_currentLatitude;
    static double           s_currentLongitude;

    LSHandle*              m_service;

    AmbientLightSensor*    m_als;
    bool           m_alsDisabled;
    bool                   m_powerdOnline;
    int32_t                m_chargerConnected;
    int32_t                m_batteryL;

    bool                   m_onWhenConnected;
    bool                   m_chargerDNASTHeld;
    bool                   m_drop_key;
    bool                   m_drop_pen;
    bool                   m_allow_move;
    int32_t                m_dnast;
    int32_t                m_blockedPowerKey;

    bool                   m_hasSlider;
    bool                   m_sliderOpen;
    enum                   {SLIDING_NOW = 2, SLIDING_WAIT = 1, NOT_SLIDING = 0} m_slidingNow;
    uint32_t               m_slidingStart;

    bool                   m_dropPowerKey;
    bool                   m_penDown;
    uint32_t               m_blockId;
    uint32_t               m_metaId;
    uint32_t               m_lastEvent;
    uint32_t               m_lastUserEvent;
    uint32_t               m_lastInternalEvent;
    uint32_t               m_lastKey;
    int32_t                m_dimTimeout;
    int32_t                m_offTimeout;
    int32_t                m_totalTimeout;
    int32_t                m_lockedOffTimeout;
    int32_t                m_activityTimeout;
    int32_t                m_powerKeyTimeout;
    bool                   m_onCall;
    bool           m_demo;
    bool           m_homeKeyDown;

    bool           m_bootFinished;

    int32_t                m_alertState;
    /* Whether m_alertState was recorded by an incoming call rather than a
     * banner or generic alert. Calls keep their own hand-back rules. */
    bool                   m_alertIsCall;
    int32_t                m_proximityCount;
    bool                   m_proximityEnabled;
    bool                   m_proximityActivated;
    /* Qt Sensors, not nyx: the same stack AmbientLightSensor uses, which is
     * the only one that works on hybris devices. Created on the first
     * proximityOn() so a device that never takes a call never opens it. */
    QProximitySensor*      m_proximitySensor;

    /* Double tap to wake: the touch panel's own wake gesture, armed through
     * nyx (NYX_TOUCHPANEL_MODE_WAKE_GESTURE). m_tapToWake is the user's
     * setting; m_tapToWakeSupported is whether this device's panel has the
     * gesture; m_wakeGestureArmed is what the panel was last told, which lags
     * the setting while the display is off (see armWakeGesture).
     * A gesture is checked against the proximity sensor before it lights the
     * display, with a sensor of its own that listens while the display is
     * off and the gesture armed (see watchWakeProximity). */
    bool                   m_tapToWake;
    bool                   m_tapToWakeSupported;
    bool                   m_wakeGestureArmed;
    bool                   m_wakeGesturePending;
    QProximitySensor*      m_wakeProximitySensor;
    int                    m_wakeProximityReadings;   // since the sensor was started
    bool                   m_wakeProximityCovered;    // what the last of them said
    bool                   m_wakeProximityWatching;   // the sensor is running, start() has returned
    gint64                 m_wakeProximitySince;      // when it was started, monotonic us
    Timer<DisplayManager>* m_wakeProximityTimer;

    LSMessageToken         m_calbackOnToken;
    LSMessageToken         m_calbackOffToken;

    bool                   m_displayOn;
    bool                   m_touchpanelIsOn;
    bool                   m_backlightIsOn;
    bool           m_activeTouchpanel;
    Timer<DisplayManager>* m_activity;
    Timer<DisplayManager>* m_power;
    Timer<DisplayManager>* m_slider;
    Timer<DisplayManager>* m_alertTimer;
    Timer<DisplayManager>* m_watchdog;
    Timer<DisplayManager>* m_bannerWakeTimer;
    int32_t                m_maxBrightness;

    std::string        m_puckId;

    DisplayStateBase* m_currentState;
    DisplayStateBase** m_displayStates;
    DisplayLockState  m_lockState;
    // Fail-closed: until luna-authmanager's first getDeviceLockMode reply
    // lands, act as if a passcode is set. The lock screen's own unlock
    // (DisplayEventUnlockScreen) is never gated by this, so a device
    // without a passcode is not locked out - only implicit unlocks (USB,
    // dock) wait for the authoritative answer.
    bool m_unlockRequiresPasscode = true;
    // Whether a passcode is set (lockMode not "none"); fail-closed in the
    // same way until the first reply.
    bool m_passcodeSet = true;
    LSMessageToken m_lockModeCallToken = LSMESSAGE_TOKEN_INVALID;
    // Whether a getDeviceLockMode reply carrying lockMode has landed yet.
    bool m_lockModeKnown = false;
    // An implicit unlock (the boot DisplayOn enter, USB, dock) that was
    // refused only because the lock mode was not known yet. The first
    // answer releases it if no passcode is needed and nothing has locked
    // the device on purpose since (m_lockGeneration still matches and the
    // state machine is still where the refusal left it).
    bool m_unlockDeferred = false;
    uint32_t m_deferredUnlockGeneration = 0;
    DisplayState m_deferredUnlockState = DisplayStateOff;
    void releaseDeferredUnlock();

    // An unlock waiting for luna-authmanager to spend its token.
    struct PendingUnlock
    {
        DisplayManager* dm;
        LSHandle* sh;
        LSMessage* message;       // the caller's request, referenced until answered
        LSMessageToken call;      // the consumeUnlockToken call
        uint32_t lockGeneration;
        bool turnOn;              // setState "unlock" lights the display too
    };

    // Bumped by every lock(): a token unlock asked for before it is void.
    uint32_t m_lockGeneration = 0;
    std::vector<PendingUnlock*> m_pendingUnlocks;

    SuspendBlocker<DisplayManager> m_suspendBlocker;

    /* Glance: with the display off, the panel stays lit in its low-power mode
     * (the compositor's "doze", HWC2 DOZE on Halium) at a low
     * brightness, for the shell to show a clock on, instead of being powered
     * down. m_glance is the user's setting. m_glanceSupported is whether the
     * machine has such a mode: [Display] LowPowerDisplay in luna.conf or
     * luna-platform.conf, because a hwcomposer that accepts doze does not
     * mean the panel has a low-power mode (a video mode panel treats it as
     * plain on), and cleared if the compositor refuses it. m_glanceShown is
     * whether the panel is dozing with the glance up now.
     *
     * The glance is taken down, the panel powered off, while the display
     * stays off (glanceWanted):
     * - m_glanceTimedOut: m_glanceTimeout seconds (the user's glanceTimeout,
     *   0 for never) after the display went off.
     * - m_glanceDismissed: the power key, pressed with the glance up.
     * - the proximity sensor covered: a pocket, a bag, face down. It comes
     *   back when the sensor clears.
     * - the battery under m_glanceMinBattery percent ([Display]
     *   GlanceMinBattery, 0 for no limit) with no charger. It comes back
     *   with a charger.
     * The first two last until the display is next on. */
    bool                   m_glance;
    bool                   m_glanceSupported;
    int                    m_glanceBrightness;
    bool                   m_glanceShown;
    int                    m_glanceTimeout;
    bool                   m_glanceTimedOut;
    bool                   m_glanceDismissed;
    int                    m_glanceMinBattery;
    /* The glance timeout runs on the kernel's alarm timer, a timerfd on
     * CLOCK_BOOTTIME_ALARM: the device suspends with the glance up, the
     * time it spends suspended counts, and the timeout wakes it to take the
     * glance down. Without CAP_WAKE_ALARM, CLOCK_BOOTTIME: suspended time
     * counts, but the timeout is only seen at the next wake. */
    int                    m_glanceAlarmFd;
    guint                  m_glanceAlarmSource;
    bool                   m_glanceAlarmArmed;
    void armGlanceAlarm (int seconds);
    void disarmGlanceAlarm ();
    static gboolean glanceAlarmReady (gint fd, GIOCondition condition, gpointer ctx);
    bool glanceWanted ();
    bool glanceWatchesProximity () const;
    void readGlanceConfig ();
    void glanceRefused ();
    void refreshGlance (const char *why);
    bool glanceTimeoutFired ();
    /* [Display] GlanceDozeSuspend: the panel holds its frame in the glance
     * ("dozeSuspend") instead of refreshing it ("doze"). */
    bool                   m_glanceDozeSuspend;
    void setGlanceShown (bool shown);
    /* The glance's clock: at each minute while the glance is up, the device
     * is woken (a timerfd on CLOCK_REALTIME_ALARM, absolute, cancelled by a
     * change of the clock), subscribers hear "glanceTick", and suspend waits
     * GLANCE_TICK_AWAKE_MS for the shell to draw. */
    int                    m_glanceTickFd;
    guint                  m_glanceTickSource;
    bool                   m_glanceTickArmed;
    guint                  m_glanceTickAwake;
    void armGlanceTick ();
    void disarmGlanceTick ();
    void glanceTicked ();
    static gboolean glanceTickReady (gint fd, GIOCondition condition, gpointer ctx);
    static gboolean glanceTickAwakeOver (gpointer ctx);

    bool m_powerKeyPressEventScheduled;

    // What the compositor was last told about the panel (true = on) and the
    // in-flight request, see updateCompositorDisplayState()
    bool                   m_compositorDisplayOn;
    bool                   m_compositorPendingOn;
    bool                   m_compositorPendingDoze;
    LSMessageToken         m_compositorCallToken;
    Timer<DisplayManager>* m_compositorTimer;

    // The glance on a lit panel is dimmed and put in the panel's low-power
    // mode only once the shell has drawn it (control/glanceDrawn), where a
    // shell has said it confirms (a glanceDrawn subscription); see
    // waitForGlanceDraw().
    int                    m_glanceDrawers;
    bool                   m_glanceDrawn;
    Timer<DisplayManager>* m_glanceDrawTimer;
    // With such a shell and [Display] GlanceDozeSuspend, the panel goes to
    // "doze" first and to "dozeSuspend" only once the glance's face is drawn
    // too; see glanceFaceDrawn().
    bool                   m_glanceFaceDrawn;
    bool                   m_compositorHeldDoze;
    Timer<DisplayManager>* m_glanceFaceTimer;

    bool off (sptr<Event> event = 0);
    bool on (sptr<Event> event = 0);
    bool dim (sptr<Event> event = 0);

    bool timeout();
    bool activity();
    bool inactivityWatchdog();
    int  watchdogPeriod() const;
    bool power();
    bool slider();
    bool alertTimerCallback();
    bool bannerWakeCallback();
    int32_t touchpanelModeMask(bool keyboard) const;
    void armWakeGesture();
    void wakeFromGesture();
    void watchWakeProximity(bool watch);
    void decideWakeGesture();
    void endWakeProximityCheck();
    bool wakeProximityTimeout();
    int  alertRestoreState() const;
    bool updateTimeout(int timeoutInMs);
    bool setTimeout (int timeout);
    bool notifySubscribers(int type, sptr<Event> event = 0);
    bool updateBrightness ();
    int32_t getDisplayBrightness ();
    int32_t getKeypadBrightness ();
    DisplayState currentState() const;
    void setTouchpanelMode (bool active);

    friend class DisplayStateBase;
    // tests/unit: reads the state the bus callbacks leave behind.
    friend struct DisplayManagerTestPeer;

    void    changeDisplayState (DisplayState newDisplayState, DisplayState oldDisplayState, DisplayEvent displayEvent, sptr<Event> event);
    bool    updateLockState (DisplayLockState lockState, DisplayState state, DisplayEvent displayEvent);
    // used by DisplayStateBase class to change current state. Returns false is target lockState couldn't be reached

    void handleLockStateChange(int state, int displayEvent);

    void displayOn(bool als);
    void displayAdjust();
    void displayOff();
    void displayDim();

    bool proximityOn();
    bool proximityOff();

    void emitDisplayStateChange (int displaySignal);
    void requestCurrentLocation();

    // internal methods
    void backlightOn (int displayBrightness, int keyBrightness);
    static void backlightOnCallback (void* ctx);
    void backlightOff();
    static void backlightOffCallback (void* ctx);

    bool touchPanelOn();
    bool touchPanelOff();
    static bool touchPanelOffCallback (LSHandle* sh, LSMessage* message, void* ctx);
    static bool updateCompassBearingInfo(LSHandle* sh, LSMessage* message, void* ctx);
    static bool displayBlankedCallback(LSHandle *service, LSMessage *message, void *user_data);

    void initStates();
    void clearStates();

    static void changeVsyncControl(bool enable);

    void markBootFinished(bool finished);

    // panel power via the compositor (com.webos.surfacemanager/setDisplayState)
    void updateCompositorDisplayState(bool on);
    void compositorDisplayStateDone(bool on, bool confirmed);
    bool compositorTimeout();
    bool waitForGlanceDraw();
    void stopGlanceDrawWait();
    bool glanceDrawTimeout();
    bool glanceFaceTimeout();
    void glanceFaceDrawn();
    static bool compositorDisplayStateCallback(LSHandle *sh, LSMessage *message, void *ctx);
    static bool compositorServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx);

    static bool displayOnCallback(LSHandle *handle, LSMessage *message, gpointer context);
    static bool displayOffCallback(LSHandle *handle, LSMessage *message, gpointer context);

    bool unlockRequiresPasscode() const;
    bool unlockRequiresToken() const;
    static bool cbDeviceLockModeChanged(LSHandle* handle, LSMessage* message, void* ctx);

    /*
     * An unlock asked for over the bus (setLockStatus or setState "unlock")
     * while a passcode is set takes the token luna-authmanager gave the
     * caller for the right passcode. It is spent there
     * (com.webos.service.auth/consumeUnlockToken) before anything unlocks,
     * and the caller is answered once it has been: true and unlocked, or
     * false and still locked. A lock in between voids the request.
     */
    bool requestTokenUnlock(LSHandle* sh, LSMessage* message, struct json_object* root,
                            bool turnOn, const char*& errorText);
    static bool cbUnlockTokenSpent(LSHandle* sh, LSMessage* reply, void* ctx);
    void finishTokenUnlock(PendingUnlock* p, bool valid);

private Q_SLOTS:

    void slotEmergencyMode (bool enable);
    void slotAlsEnabled (bool enable);
    void slotShowIME();
    void slotHideIME();
    void slotBluetoothKeyboardActive(bool active);
    void slotAirplaneModeChanged(bool change);
    void slotPostMaximumBrightness(int brightness);
    void slotProximityChanged();
    void slotWakeProximityChanged();

Q_SIGNALS:

    void signalDisplayStateChange(int state);
    void signalPuckConnected(bool connected);
    void signalDisplayMaxBrightnessChanged(int brightness);
};


#endif /* DISPLAYMANAGER_H */

