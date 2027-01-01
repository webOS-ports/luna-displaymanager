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

#include "DisplayManager.h"

#include "AmbientLightSensor.h"
#include "Common.h"
#include "CustomEvents.h"
#include "DeviceInfo.h"
#include "DisplayStates.h"
#include "HostBase.h"
#include "JSONUtils.h"
#include "Preferences.h"
#include "Settings.h"
#include "Time.h"

#ifdef HAS_NYX
#include <nyx/nyx_client.h>
#include "NyxSensorConnector.h"
#endif

#include <QKeyEvent>

#include <SysMgrDeviceKeydefs.h>

#include <json.h>

#include <glib.h>
#include <glib-unix.h>
#include <luna-service2/lunaservice.h>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <climits>

#include <sys/timerfd.h>
#include <unistd.h>

#if defined(HAS_LUNA_PREF)
#include <lunaprefs.h>
#endif

#define DISPLAY_APPID "com.palm.display"
#define URI_PREFS_SET "palm://com.palm.preferences/appProperties/setAppProperty"

#define URI_SIGNAL_ADDMATCH "palm://com.palm.lunabus/signal/addmatch"
// Signals, so the bus delivers them by category and method alone and the
// service name is only there to say who listens: batteryd answers each with
// a broadcast of its status signals (chargerStatus and USBDockStatus, or
// batteryStatus), which it otherwise only sends on a change.
#define URI_BATTERY_SIGNAL_REQUEST "luna://com.webos.service.battery/com/palm/power/batteryStatusQuery"
#define URI_CHARGER_SIGNAL_REQUEST "luna://com.webos.service.battery/com/palm/power/chargerStatusQuery"
// The last position any client got, for the compass's magnetic declination.
// Nothing is switched on to get it: the declination barely changes across a
// country, and com.palm.location's getCurrentPosition, which used to start a
// fix, is gone from the location service.
#define URI_LBS_GETCACHEDPOS             "luna://com.webos.service.location/getCachedPosition"

#define URI_SLIDER_STATUS_REQUEST "palm://com.palm.keys/switches/status"

#define JSON_CHARGER_SIGNAL_ADDMATCH "{\"category\":\"/com/palm/power\",\"method\":\"chargerStatus\"}"
#define JSON_USBDOCK_SIGNAL_ADDMATCH "{\"category\":\"/com/palm/power\",\"method\":\"USBDockStatus\"}"
#define JSON_BATTERY_SIGNAL_ADDMATCH "{\"category\":\"/com/palm/power\",\"method\":\"batteryStatus\"}"
#define JSON_SIGNAL_REQUEST "{}"

#define JSON_SLIDER_STATUS_REQUEST "{\"get\":\"slider\"}"

/* Keypad backlight per ALS region, as a percentage of the brightness the
 * display would have used.
 *
 * The keys follow the light on the opposite curve to the panel: a lit keyboard
 * earns its drain in the dark and is pointless in daylight, where the legends
 * are perfectly readable on their own. The panel's own scales (Settings'
 * BrightnessDarkScale and its siblings, default 10 for dark) dim as the light
 * drops, which is the right shape for something you look at and the wrong one
 * for something you look for.
 *
 * Constants rather than Settings keys because there are no keypad keys in
 * luna-sysmgr-common's Settings and this file is not the place to invent a
 * cross-repository setting; the ratios are the ones the athena-extras keyboard
 * backlight script used, tuned by hand on a BlackBerry KEY2 (96, 64 and 32 of
 * that LED's 255 steps).
 */
#define KEYPAD_DARK_SCALE     100
#define KEYPAD_DIM_SCALE       67
#define KEYPAD_INDOOR_SCALE    33
#define URI_AUDIOD_STATUS "palm://org.webosports.service.audio/getStatus"
#define JSON_AUDIOD_SUBSCRIBE "{\"subscribe\":true}"

#define URI_DISPLAY_POWER_KEY_SIGNAL "palm://com.palm.display/com/palm/display/powerKeyPressed"
#define JSON_DISPLAY_POWER_KEY_SIGNAL "{\"showDialog\":true}"

#define WATCHDOG_MIN_PERIOD_MS 5000

#define URI_COMPOSITOR_SET_DISPLAY_STATE "luna://com.webos.surfacemanager/setDisplayState"
// The compositor's answer to a panel power state it does not have.
#define COMPOSITOR_ERR_UNSUPPORTED_STATE 109
// How long suspend waits after a glance tick, for the shell to draw it.
#define GLANCE_TICK_AWAKE_MS 1000
// What a compositor that knows only "on" and "off" answers to anything else.
#define COMPOSITOR_ERR_INVALID_STATE 107
// Backlight level (as for maximumBrightness) while the glance is up, unless
// [Display] GlanceBrightness says otherwise.
#define DEFAULT_GLANCE_BRIGHTNESS 10
// Seconds the glance stays up after the display went off (the glanceTimeout
// setting), 0 for as long as the display is off.
#define DEFAULT_GLANCE_TIMEOUT_S 600
// Battery percentage under which a display that goes off goes dark instead
// of showing the glance, unless on a charger, unless [Display]
// GlanceMinBattery says otherwise (0: no limit).
#define DEFAULT_GLANCE_MIN_BATTERY 15

// sysmgr-common's SCHEMA_ macros stop at eight properties: setProperty's
// last three go in as one, joined as the macros join the rest.
#define SET_PROPERTY_WAKE_PROPERTIES \
    REQUIRED(tapToWake, boolean) "," REQUIRED(glance, boolean) "," REQUIRED(glanceTimeout, integer)
// Longest we wait for the compositor to confirm a panel power change
// before carrying on (raising the backlight / allowing suspend) anyway.
#define COMPOSITOR_REPLY_TIMEOUT_MS 500
// Longest a lit panel waits for the shell to draw the glance before it is
// dimmed and put in its low-power mode anyway.
#define GLANCE_DRAW_TIMEOUT_MS 500

#define DEFAULT_TIMEOUT          120
#define DEFAULT_BRIGHTNESS       40

#define MINIMUM_ON_BRIGHTNESS     1  // do not go below 1 as we can messup the touchpanel.
#define MINIMUM_DIMMED_BRIGHTNESS 1  //

#define DISPLAY_UNDEFINED  -1
#define DISPLAY_OFF         0
#define DISPLAY_DIMMED      1
#define DISPLAY_ON          2

#define DNAST_SUBSCRIPTION_KEY "DNAST"
#define POWER_KEY_BLOCK_SUBSCRIPTION_KEY "PKBSK"
#define PROXIMITY_SUBSCRIPTION_KEY "PESK"

#define SLIDER_TIMEOUT 1500
#define SLIDER_MINTIME 200
#define ALERT_TIMEOUT  6000
// A banner only lights an off display if it is still showing after this
// long; luna-next-cardshell pulses banner-activated/deactivated within
// ~70 ms for transient banners (e.g. "charger disconnected").
#define BANNER_WAKE_DELAY_MS 250
#define SLIDER_LOCK_TIMEOUT  2000
#define TOUCHPANEL_DELAY 200
#define DISPLAY_LOCK_TIMEOUT 2000

DisplayManager* DisplayManager::m_instance = NULL;

double DisplayManager::s_currentLatitude = 0.0;
double DisplayManager::s_currentLongitude = 0.0;

typedef struct DisplayCallbackCtx
{
    DisplayManager* ctx;
    bool isPublic;
} DisplayCallbackCtx_t;

static DisplayCallbackCtx_t publicCtx;
static DisplayCallbackCtx_t privateCtx;

/*! \page com_palm_display Service API com.palm.display/
 *
 * Public methods:
 * - \ref com_palm_display_status
 */
// when using LSPalmServiceRegisterCategory, the public methods are mirrored
// in the private methods
static LSMethod publicDisplayMethods[] = {
    {"status", DisplayManager::controlStatus, LUNA_METHOD_FLAGS_NONE},
    {nullptr, nullptr, LUNA_METHOD_FLAGS_NONE},
};

/*! \page com_palm_display_control Service API com.palm.display/control/
 *
 * Private methods:
 * - \ref com_palm_display_control_set_state
 * - \ref com_palm_display_control_set_property
 * - \ref com_palm_display_control_get_property
 * - \ref com_palm_display_control_status
 * - \ref com_palm_display_control_glance_drawn
 */
static LSMethod privateDisplayMethods[] = {
    {"setState", DisplayManager::controlSetState, LUNA_METHOD_FLAGS_NONE},
    {"setProperty", DisplayManager::controlSetProperty, LUNA_METHOD_FLAGS_NONE},
    {"getProperty", DisplayManager::controlGetProperty, LUNA_METHOD_FLAGS_NONE},
    {"status", DisplayManager::controlStatus, LUNA_METHOD_FLAGS_NONE},
//    {"setCallStatus", DisplayManager::controlCallStatus, LUNA_METHOD_FLAGS_NONE},
    {"lockStatus", DisplayManager::controlLockStatus, LUNA_METHOD_FLAGS_NONE},
    {"setLockStatus", DisplayManager::controlSetLockStatus, LUNA_METHOD_FLAGS_NONE},
    {"alert", DisplayManager::controlAlert, LUNA_METHOD_FLAGS_NONE},
    {"notifyUserActivity", DisplayManager::controlNotifyUserActivity, LUNA_METHOD_FLAGS_NONE},
    {"glanceDrawn", DisplayManager::controlGlanceDrawn, LUNA_METHOD_FLAGS_NONE},
    {nullptr, nullptr, LUNA_METHOD_FLAGS_NONE},
};

LSSignal displaySignals[] = {
    { "powerKeyPressed", LUNA_SIGNAL_FLAGS_NONE },
    {nullptr, LUNA_SIGNAL_FLAGS_NONE},
};

// The queries requestPowerStatus() sends. ls2 delivers a signal whether or
// not it is declared here, but warns at every send of one that is not.
LSSignal powerSignals[] = {
    { "batteryStatusQuery", LUNA_SIGNAL_FLAGS_NONE },
    { "chargerStatusQuery", LUNA_SIGNAL_FLAGS_NONE },
    {nullptr, LUNA_SIGNAL_FLAGS_NONE},
};

DisplayManager::DisplayManager()
    : m_service(0)
    , m_als(0)
    , m_alsDisabled(false)
    , m_powerdOnline(false)
    , m_chargerConnected(CHARGER_NONE)
    , m_batteryL(100)
    , m_onWhenConnected(false)
    , m_chargerDNASTHeld(false)
    , m_drop_key(false)
    , m_drop_pen(false)
    , m_allow_move(false)
    , m_dnast(0)
    , m_blockedPowerKey(0)
    , m_hasSlider(DeviceInfo::instance()->keyboardSlider())
    , m_sliderOpen(false)
    , m_slidingNow(NOT_SLIDING)
    , m_slidingStart(0)
    , m_dropPowerKey(false)
    , m_penDown(false)
    , m_blockId(0)
    , m_metaId(0)
    , m_lastEvent(0)
    , m_lastKey(0)
    , m_dimTimeout(DEFAULT_TIMEOUT * 2000 / 3)
    , m_offTimeout(DEFAULT_TIMEOUT * 1000 / 3)
    , m_totalTimeout (DEFAULT_TIMEOUT * 1000)
    , m_lockedOffTimeout (Settings::LunaSettings()->lockScreenTimeout)
    , m_activityTimeout(DEFAULT_TIMEOUT *1000)
    , m_powerKeyTimeout(1500)
    , m_onCall(false)
    , m_demo(false)
    , m_bootFinished(false)
    , m_alertState(DISPLAY_UNDEFINED)
    , m_alertIsCall(false)
    , m_proximityCount(0)
    , m_proximityEnabled(false)
    , m_proximityActivated(false)
    , m_proximitySensor(NULL)
    , m_tapToWake(false)
    , m_tapToWakeSupported(false)
    , m_glance(false)
    , m_glanceSupported(false)
    , m_glanceBrightness(DEFAULT_GLANCE_BRIGHTNESS)
    , m_glanceShown(false)
    , m_glanceTimeout(DEFAULT_GLANCE_TIMEOUT_S)
    , m_glanceTimedOut(false)
    , m_glanceDismissed(false)
    , m_glanceMinBattery(DEFAULT_GLANCE_MIN_BATTERY)
    , m_glanceAlarmFd(-1)
    , m_glanceAlarmSource(0)
    , m_glanceAlarmArmed(false)
    , m_glanceDozeSuspend(false)
    , m_glanceTickFd(-1)
    , m_glanceTickSource(0)
    , m_glanceTickArmed(false)
    , m_glanceTickAwake(0)
    , m_wakeGestureArmed(false)
    , m_wakeGesturePending(false)
    , m_wakeProximitySensor(NULL)
    , m_wakeProximityReadings(0)
    , m_wakeProximityCovered(false)
    , m_wakeProximityWatching(false)
    , m_wakeProximitySince(0)
    , m_wakeProximityTimer(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::wakeProximityTimeout))
    , m_calbackOnToken(0)
    , m_calbackOffToken(0)
    , m_displayOn(false)
    , m_touchpanelIsOn(false)
    , m_backlightIsOn (false)
    , m_activeTouchpanel (false)
    , m_activity(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::activity))
    , m_power(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::power))
    , m_slider(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::slider))
    , m_alertTimer(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::alertTimerCallback))
    , m_watchdog(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::inactivityWatchdog))
    , m_bannerWakeTimer(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::bannerWakeCallback))
    , m_maxBrightness(DEFAULT_BRIGHTNESS)
    , m_currentState (NULL)
    , m_displayStates (NULL)
    , m_lockState(DisplayLockInvalid)
    , m_homeKeyDown(false)
    , m_suspendBlocker(HostBase::instance()->mainLoop(),
                       this, &DisplayManager::allowSuspend, &DisplayManager::setSuspended)
    , m_powerKeyPressEventScheduled(false)
    , m_compositorDisplayOn(true)
    , m_compositorPendingOn(true)
    , m_compositorPendingDoze(false)
    , m_compositorCallToken(LSMESSAGE_TOKEN_INVALID)
    , m_compositorTimer(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::compositorTimeout))
    , m_glanceDrawers(0)
    , m_glanceDrawn(false)
    , m_glanceDrawTimer(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::glanceDrawTimeout))
    , m_glanceFaceDrawn(false)
    , m_compositorHeldDoze(false)
    , m_glanceFaceTimer(new Timer<DisplayManager>(HostBase::instance()->masterTimer(), this, &DisplayManager::glanceFaceTimeout))
{
    GMainLoop* mainLoop = HostBase::instance()->mainLoop();

    LSError lserror;
    LSErrorInit(&lserror);
    bool result;

    initStates();

    // connect(SystemUiController::instance(), SIGNAL(signalEmergencyMode(bool)), this, SLOT(slotEmergencyMode(bool)));
    connect(Preferences::instance(), SIGNAL(signalAlsEnabled(bool)), this, SLOT(slotAlsEnabled(bool)));
    // connect(IMEController::instance(), SIGNAL(signalShowIME()), this, SLOT(slotShowIME()));
    // connect(IMEController::instance(), SIGNAL(signalHideIME()), this, SLOT(slotHideIME()));
    connect(HostBase::instance(), SIGNAL(signalBluetoothKeyboardActive(bool)), this, SLOT(slotBluetoothKeyboardActive(bool)));
    connect(Preferences::instance(), SIGNAL(signalAirplaneModeChanged(bool)), this, SLOT(slotAirplaneModeChanged(bool)));
    // signalDisplayMaxBrightnessChanged was emitted but nothing listened; it is
    // now what drives the getProperty subscription, so every path that changes
    // the value notifies subscribers without each one having to remember to.
    connect(this, &DisplayManager::signalDisplayMaxBrightnessChanged,
            this, &DisplayManager::slotPostMaximumBrightness);

    m_lastEvent = Time::curTimeMs();
    m_lastKey= m_lastEvent;

    /* save off the service handle */
    result = LSRegister(DISPLAY_APPID, &m_service, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterCategory (m_service, "/", publicDisplayMethods, NULL, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    publicCtx.ctx = this;
    publicCtx.isPublic = true;

    result = LSCategorySetData (m_service, "/", &publicCtx, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterCategory (m_service, "/control", privateDisplayMethods, NULL, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    privateCtx.ctx = this;
    privateCtx.isPublic = false;

    result = LSCategorySetData (m_service, "/control", &privateCtx, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterCategory (m_service, "/com/palm/power", NULL, powerSignals, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterCategory (m_service, "/com/palm/display", NULL, displaySignals, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSGmainAttach (m_service, mainLoop, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSSubscriptionSetCancelFunction(m_service, DisplayManager::cancelSubscription, this, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    result = LSCall(m_service, URI_SIGNAL_ADDMATCH, JSON_CHARGER_SIGNAL_ADDMATCH, DisplayManager::chargerCallback, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    result = LSCall(m_service, URI_SIGNAL_ADDMATCH, JSON_USBDOCK_SIGNAL_ADDMATCH, DisplayManager::usbDockCallback, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    result = LSCall(m_service, URI_SIGNAL_ADDMATCH, JSON_BATTERY_SIGNAL_ADDMATCH, DisplayManager::batteryCallback, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    result = LSRegisterServerStatusEx(m_service, "com.webos.surfacemanager", DisplayManager::compositorServiceNotification, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterServerStatusEx(m_service, "com.webos.service.battery", DisplayManager::batteryServiceNotification, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterServerStatusEx(m_service, "org.webosports.bootmgr", DisplayManager::bootMgrServiceNotification, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }

    result = LSRegisterServerStatusEx(m_service, "com.palm.systemmanager", DisplayManager::authServiceNotification, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    // com.palm.keys has had no provider since its half of the old key
    // handling was stripped from the monolith years ago; the watch is kept
    // for parity and fires only if a provider ever returns. Slider state
    // simply stays at its default until then.
    result = LSRegisterServerStatusEx(m_service, "com.palm.keys", DisplayManager::keysServiceNotification, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    result = LSRegisterServerStatusEx(m_service, "com.palm.audio", DisplayManager::audiodServiceNotification, this, NULL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    bool qemu = HostBase::hostIsQemu();
    if (!qemu)
    {
        // check if the service is up
        result = LSRegisterServerStatusEx(m_service, "com.webos.service.sleep",
                DisplayManager::powerdServiceNotification, this, NULL, &lserror);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    m_instance = this;

    readGlanceConfig ();

    // initialize als
    m_als = new AmbientLightSensor ();
    connect(m_als, &AmbientLightSensor::currentRegionChanged, this, &DisplayManager::updateBrightness);

#if defined(HAS_LUNA_PREF)
    char *build = NULL;
    LPErr err = LPSystemCopyStringValue ("com.palm.properties.buildName", &build);
    if (LP_ERR_NONE == err && NULL != build)
    {
        if (0 == strcmp ("Nova-Demo", build))
        {
            g_warning ("%s: running in demo mode", __PRETTY_FUNCTION__);
            m_demo = true;
        }
        g_free (build);
    }
#endif

    // get the default brightness
#if defined(HAS_LUNA_PREF)
    LPAppHandle prefHandle = NULL;
    LPErr e = LPAppGetHandle (DISPLAY_APPID, &prefHandle);
    if (LP_ERR_NONE == e && prefHandle)
    {
        // restore the preferences :-)
        json_object* object = 0;
        LPAppCopyValueCJ (prefHandle, "maximumBrightness", &object);
        if (object)
        {
            m_maxBrightness = json_object_get_int(json_object_object_get(object, "maximumBrightness"));
            m_maxBrightness = qBound(MINIMUM_ON_BRIGHTNESS, m_maxBrightness, 100);
            json_object_put(object);
            object = 0;
        }

        // maybe we should get more preferences here
        LPAppCopyValueCJ (prefHandle, "timeout", &object);
        if (object)
        {
            // setTimeout() takes anything out of range for the default.
            int timeout = json_object_get_int(json_object_object_get(object, "timeout"));
            setTimeout ((timeout > 0 && timeout <= INT_MAX / 1000) ? timeout * 1000 : 0);
            json_object_put(object);
            object = 0;
        }

        LPAppCopyValueCJ (prefHandle, "onWhenConnected", &object);
        if (object)
        {
            m_onWhenConnected = json_object_get_boolean(json_object_object_get(object, "onWhenConnected"));
            json_object_put(object);
            object = 0;
        }

        LPAppCopyValueCJ (prefHandle, "tapToWake", &object);
        if (object)
        {
            m_tapToWake = json_object_get_boolean(json_object_object_get(object, "tapToWake"));
            json_object_put(object);
            object = 0;
        }

        LPAppCopyValueCJ (prefHandle, "glance", &object);
        if (object)
        {
            m_glance = json_object_get_boolean(json_object_object_get(object, "glance"));
            json_object_put(object);
            object = 0;
        }

        LPAppCopyValueCJ (prefHandle, "glanceTimeout", &object);
        if (object)
        {
            json_object *value = json_object_object_get(object, "glanceTimeout");
            if (value && json_object_is_type(value, json_type_int) && json_object_get_int(value) >= 0)
                m_glanceTimeout = json_object_get_int(value);
            json_object_put(object);
            object = 0;
        }

        // discard the prefs handle
        LPAppFreeHandle (prefHandle, false);
    }
#else
    // modify defaults when luna-prefs not supported
    m_onWhenConnected = true;
    setTimeout(DEFAULT_TIMEOUT * 1000);
    m_maxBrightness = DEFAULT_BRIGHTNESS;

#endif

    // The display counts as off here, so this only asks the panel whether
    // it has the gesture; the setting reaches it when the display next goes
    // off (see armWakeGesture).
    armWakeGesture ();

    m_currentState->enter(DisplayStateOff, DisplayEventApiOn, NULL); // initializing state
    m_activity->start (m_activityTimeout);
    m_watchdog->start (watchdogPeriod());
}

DisplayManager* DisplayManager::instance (void)
{
    return DisplayManager::m_instance;
}

void DisplayManager::initStates()
{
    m_displayStates = new DisplayStateBase* [DisplayStateMax];
    m_displayStates [DisplayStateOff] = new DisplayOff;
    m_displayStates [DisplayStateOffOnCall] = (DisplayStateBase*) new DisplayOffOnCall;
    m_displayStates [DisplayStateOn] = (DisplayStateBase*) new DisplayOn;
    m_displayStates [DisplayStateOnLocked] = (DisplayStateBase*) new DisplayOnLocked;
    m_displayStates [DisplayStateDim] = (DisplayStateBase*) new DisplayDim;
    m_displayStates [DisplayStateOnPuck] = (DisplayStateBase*) new DisplayOnPuck;
    m_displayStates [DisplayStateDockMode] = (DisplayStateBase*) new DisplayDockMode;
    m_displayStates [DisplayStateOffSuspended] = (DisplayStateBase*) new DisplayOffSuspended;

    m_currentState = m_displayStates[DisplayStateOn];
}

void DisplayManager::clearStates()
{
    delete m_displayStates[DisplayStateOff];
    delete m_displayStates[DisplayStateOffOnCall];
    delete m_displayStates[DisplayStateOn];
    delete m_displayStates[DisplayStateOnLocked];
    delete m_displayStates[DisplayStateDim];
    delete m_displayStates[DisplayStateOnPuck];
    delete m_displayStates[DisplayStateDockMode];
    delete m_displayStates[DisplayStateOffSuspended];
    memset(m_displayStates, 0, sizeof(DisplayStateBase*) * DisplayStateMax);
    m_currentState = NULL;
}

GMainLoop* DisplayManager::mainLoop()
{
    return HostBase::instance()->mainLoop();
}

bool DisplayManager::isUSBCharging() const
{
    return (m_chargerConnected & CHARGER_USB) ? true : false;
}

bool DisplayManager::isOnCall() const
{
    return m_onCall || m_proximityEnabled;
    // if prox enabled, treat this as on a call.
    // this is to prevent the incoherence of call status (from audiod)
    // & prox sensor status (from phone app)
}

bool DisplayManager::isDemo() const
{
    return m_demo;
}

bool DisplayManager::isSliderOpen() const
{
    return m_sliderOpen;
}

bool DisplayManager::isDNAST() const
{
    return m_dnast > 0;
}

// "On the puck" means docked on an inductive charger (Touchstone-style
// dock): that is what DockMode / OnPuck exist for. A plain USB (or wall)
// charger is NOT a dock: the display follows the normal dim/off timeouts
// while charging, unless the user opted into "onWhenConnected".
bool DisplayManager::isOnPuck() const
{
    return (m_chargerConnected & CHARGER_INDUCTIVE) ? true : false;
}

// "Stay on while charging" (preference onWhenConnected) is implemented as
// one DNAST hold that mirrors "preference set AND any charger present".
// Deriving it from the current state instead of pushing/popping on
// individual connect/disconnect events keeps the hold balanced when the
// two charger signals (chargerStatus and USBDockStatus) report the same
// change, or when the preference is toggled while charging.
void DisplayManager::updateChargerDNAST()
{
    bool want = m_onWhenConnected && (m_chargerConnected != CHARGER_NONE);

    if (want == m_chargerDNASTHeld)
        return;

    m_chargerDNASTHeld = want;
    if (want)
        pushDNAST ("dm-on-when-connected");
    else
        popDNAST ("dm-on-when-connected");
}

bool DisplayManager::isDisplayOn() const
{
    return m_displayOn;
}

bool DisplayManager::isTouchpanelOn() const
{
    return m_touchpanelIsOn;
}

bool DisplayManager::isBacklightOn() const
{
    return m_backlightIsOn;
}

int DisplayManager::dimTimeout() const
{
    return m_dimTimeout;
}

int DisplayManager::offTimeout() const
{
    return m_offTimeout;
}

// Timeout used by OnLocked (lock screen showing) and by On when it was
// entered through the setState "on" API rather than by user input. Its
// base value is LockScreenTimeout from luna.conf (60 s by default), which
// is longer than a short "timeout" preference: with timeout=20 the
// unlocked screen would go off after 20 s but the lock screen only after
// 60 s. The user's preference is the upper bound for any screen-on time,
// so never exceed it here.
int DisplayManager::lockedOffTimeout() const
{
    return std::min (m_lockedOffTimeout, m_totalTimeout);
}

int DisplayManager::lastEvent() const
{
    return m_lastEvent;
}

bool DisplayManager::hasSlider() const
{
    return m_hasSlider;
}

const std::string& DisplayManager::puckId() const
{
    return m_puckId;
}

bool DisplayManager::isProximityActivated() const
{
    return m_proximityActivated;
}

DisplayState DisplayManager::currentState() const
{
    return m_currentState->state();
}

bool DisplayManager::isLocked() const
{
    if (m_lockState == DisplayLockLocked || m_lockState == DisplayLockDockMode) {
        g_debug ("%s: display is locked", __PRETTY_FUNCTION__);
        return true;
    }

    g_debug ("%s: display is unlocked", __PRETTY_FUNCTION__);
    return false;
}

bool DisplayManager::pushDNAST(const char *id)
{
    g_warning ("%s: recieved push for DNAST from '%s'", __FUNCTION__, id);

    m_dnast++;

    // Note: the display policy must not depend on sleepd being on the bus.
    // An earlier version skipped the timer handling below while sleepd
    // was offline, which left the state's single-shot timer stopped (or
    // running) out of step with the DNAST count.
    g_debug ("%s: push (%i)", __FUNCTION__, m_dnast);

    if (m_dnast == 1)
    {
        if (currentState() == DisplayStateOff
                || currentState() == DisplayStateDim)
        {
            g_message ("%s: Calling on()", __PRETTY_FUNCTION__);
            on();
        }

    m_currentState->stopInactivityTimer();
        notifySubscribers(DISPLAY_EVENT_PUSH_DNAST);
    }

    return true;
}

bool DisplayManager::popDNAST(const char *id)
{
    g_warning ("%s: recieved pop for DNAST from '%s'", __FUNCTION__, id);

    if (m_dnast <= 0) {
        g_critical ("%s: unmatched pop: %d", __FUNCTION__, m_dnast);
        return false;
    }

    m_dnast--;

    g_debug ("%s: pop (%i)", __FUNCTION__, m_dnast);

    if (m_dnast <= 0)
    {
        g_debug ("%s: popped last DNAST, starting inactivity timer", __FUNCTION__);
        m_currentState->startInactivityTimer();
        notifySubscribers(DISPLAY_EVENT_POP_DNAST);
    }

    return true;
}


// Ask batteryd (com.webos.service.battery) for the current charger, dock
// and battery state. batteryd answers the *Query signals with its regular
// chargerStatus / USBDockStatus / batteryStatus signals, which land in the
// callbacks registered in the constructor.
//
// There is no USBDockStatus query: USBDockStatus is batteryd's status
// signal, and its answer to chargerStatusQuery includes one. Sending
// USBDockStatus "{}" here, as LunaSysMgr did, reached no one who answers
// it, only every USBDockStatus listener as an empty status - this daemon
// and the card shell's charging indicator among them.
void DisplayManager::requestPowerStatus(LSHandle *sh)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result;

    result = LSSignalSend(sh, URI_CHARGER_SIGNAL_REQUEST, JSON_SIGNAL_REQUEST, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    result = LSSignalSend(sh, URI_BATTERY_SIGNAL_REQUEST, JSON_SIGNAL_REQUEST, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }
}

// The charger state is owned by batteryd, not by sleepd: query it whenever
// batteryd (re)appears on the bus, so the display manager knows about a
// charger plugged in before it started even if sleepd is late or absent.
bool DisplayManager::batteryServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx)
{
    DisplayManager *dm = (DisplayManager *)ctx;

    if (connected)
    {
        g_message ("%s: %s is up, querying charger and battery state", __PRETTY_FUNCTION__, serviceName);
        dm->requestPowerStatus (sh);
    }

    return true;
}

bool DisplayManager::powerdServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx)
{
    DisplayManager *dm = (DisplayManager *)ctx;
    dm->m_powerdOnline = connected;

    if (connected)
    {
        // No power status query here: that is batteryd's, and
        // batteryServiceNotification asks it whenever batteryd appears.
        dm->m_lastEvent = Time::curTimeMs();
        g_message ("%s: calling on()", __PRETTY_FUNCTION__);
        dm->on ();
    }

    if (Settings::LunaSettings()->hardwareType == Settings::HardwareTypeDesktop ||
        Settings::LunaSettings()->hardwareType == Settings::HardwareTypeEmulator)
    {
        // dont (ever) go to sleep in the emulator
        dm->pushDNAST ("LunaSysMgr-on-Desktop");
    }

    return true;
}

bool DisplayManager::authServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx)
{
    DisplayManager* dm = (DisplayManager*) ctx;
    LSError lserror;
    LSErrorInit(&lserror);

    // The subscription dies with luna-authmanager. Cancel the old call
    // before (re)subscribing so a bounce cannot accumulate callmap entries,
    // and so its going-down error reply cannot race the fresh subscription.
    if (dm->m_lockModeCallToken != LSMESSAGE_TOKEN_INVALID)
    {
        if (!LSCallCancel(sh, dm->m_lockModeCallToken, &lserror))
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
            LSErrorInit (&lserror);
        }
        dm->m_lockModeCallToken = LSMESSAGE_TOKEN_INVALID;
    }

    if (connected)
    {
        // Track the lock mode for unlockRequiresPasscode().
        if (!LSCall(sh, "luna://com.palm.systemmanager/getDeviceLockMode",
                    "{\"subscribe\":true}",
                    DisplayManager::cbDeviceLockModeChanged, ctx,
                    &dm->m_lockModeCallToken, &lserror))
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return true;
}

bool DisplayManager::keysServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = true;

    if (connected)
    {
        result = LSCall(sh, URI_SLIDER_STATUS_REQUEST, JSON_SLIDER_STATUS_REQUEST, DisplayManager::sliderCallback, ctx, NULL, &lserror);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return true;
}

bool DisplayManager::audiodServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = true;

    if (connected)
    {
        result = LSCall(sh, URI_AUDIOD_STATUS, JSON_AUDIOD_SUBSCRIBE, DisplayManager::audiodCallback, ctx, NULL, &lserror);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return true;
}

bool DisplayManager::bootMgrServiceNotification(LSHandle *handle, const char *serviceName, bool connected, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = true;
    DisplayManager *dm = (DisplayManager*) ctx;

    if (connected)
    {
        result = LSCall(dm->m_service, "luna://org.webosports.bootmgr/getStatus", "{\"subscribe\":true}", DisplayManager::bootStatusCallback, dm, NULL, &lserror);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return true;
}

/* The screen has to blank while the phone is against the ear, and come back
 * when it is taken away. The state machine has always been ready for that -
 * DisplayStateOn and DisplayStateDim both move to DisplayStateOffOnCall on
 * DisplayEventProximityOn, and OffOnCall goes back on DisplayEventProximityOff -
 * and the phone app has always asked for it, by subscribing to
 * com.palm.display/control/setProperty with proximityEnabled while a call is up
 * on the earpiece. What was missing in between was anything that produced those
 * two events: nobody ever called updateState(DISPLAY_EVENT_PROXIMITY_ON).
 *
 * The reading used to arrive - if it arrived at all - as a ProximityEvent posted
 * by HostArm::readProxData() to QApplication::activeWindow(), which is null in a
 * windowless daemon, so it went nowhere. That reader is gone; this is its
 * replacement, on the same Qt Sensors stack AmbientLightSensor already uses, so
 * hybris devices are served by sensorfw's hybrisproximityadaptor exactly like
 * mainline ones are served by the evdev or sysfs adaptor.
 */
bool DisplayManager::proximityOn ()
{
    if (!m_proximityEnabled)
    {
        if (NULL == m_proximitySensor)
        {
            m_proximitySensor = new QProximitySensor(this);
            connect(m_proximitySensor, SIGNAL(readingChanged()),
                    this, SLOT(slotProximityChanged()));
        }

        if (!m_proximitySensor->start())
        {
            /* No backend, or it refused to start. Say so and carry on: the
             * caller is a phone call, and failing the whole setProperty over a
             * missing sensor would be worse than a screen that stays lit. */
            g_warning ("%s: no usable proximity sensor, the display will not "
                       "blank against the ear", __PRETTY_FUNCTION__);
        }

        m_proximityEnabled = true;
        rearmInactivityTimer ();
    }

    return true;
}

bool DisplayManager::proximityOff ()
{
    if (m_proximityActivated) {
        updateState (DISPLAY_EVENT_PROXIMITY_OFF);
    }

    if (m_proximityEnabled)
    {
        if (NULL != m_proximitySensor)
            m_proximitySensor->stop();

        m_proximityEnabled = false;
        m_proximityActivated = false;
        rearmInactivityTimer ();
    }

    return true;
}

void DisplayManager::slotProximityChanged ()
{
    if (NULL == m_proximitySensor)
        return;

    QProximityReading* reading = m_proximitySensor->reading();
    if (NULL == reading)
        return;

    /* Only act on a change. sensorfw repeats the current value on connect and
     * on every poll of some adaptors, and each repeat would otherwise re-enter
     * the state machine and cancel the inactivity timer. */
    const bool covered = reading->close();
    if (covered == m_proximityActivated)
        return;

    m_proximityActivated = covered;

    g_debug ("%s: proximity sensor reports %s", __PRETTY_FUNCTION__,
             covered ? "covered" : "clear");

    updateState (covered ? DISPLAY_EVENT_PROXIMITY_ON
                         : DISPLAY_EVENT_PROXIMITY_OFF);
}


bool DisplayManager::audiodCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"action": string, "scenario": string, "active": boolean}
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_3(REQUIRED(action, string), REQUIRED(scenario, string), REQUIRED(active, boolean)));

    DisplayManager* dm = (DisplayManager *)ctx;

    json_object *active = NULL, *action = NULL, *scenario = NULL;
    bool onCall = false;
    const char* str = LSMessageGetPayload(message);
    if (!str)
        return true;
    json_object* root = json_tokener_parse(str);
    if (!root)
        return true;

    action = json_object_object_get(root, "action");
    scenario = json_object_object_get (root, "scenario");

    if (action && scenario) {
        if (strncmp (json_object_get_string (scenario), "phone_headset", strlen ("phone_headset")) == 0
                && (strncmp (json_object_get_string (action), "enabled", strlen ("enabled")) == 0
                    || strncmp (json_object_get_string (action), "disabled", strlen ("disabled")) == 0))
        {
            g_debug ("user action with the headset, turning display on");
            dm->m_currentState->handleEvent (DisplayEventUserActivity);
        }
    }

    active = json_object_object_get(root, "inCall");
    if (active)
    {
        onCall = json_object_get_boolean(active);
        if (dm->m_onCall != onCall)
        {
            dm->m_onCall = onCall;
            if (onCall) {
                dm->updateState (DISPLAY_EVENT_ON_CALL);
            }
            else {
                dm->updateState (DISPLAY_EVENT_OFF_CALL);
                // reset the m_lastEvent when the call ends
                // to prevent the lock of the display when the display
                // turns on.
                dm->m_lastEvent = Time::curTimeMs();
                // update the display ALS state
                dm->updateState (DISPLAY_EVENT_ALS_REGION_CHANGED);
            }
            dm->rearmInactivityTimer ();
        }
    }

    json_object_put(root);

    return true;
}

bool DisplayManager::sliderCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    LSMessageToken token;

    // {"key": string, "state": string}
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_2(REQUIRED(key, string), REQUIRED(state, string)));

    DisplayManager* dm = (DisplayManager *)ctx;

    // modify the state according to the message
    // and store it in the newState
    json_object* root = 0;
    json_object* label = 0;
    const char* str = LSMessageGetPayload(message);
    if (!str)
        goto error;
    root = json_tokener_parse(str);
    if (!root)
        goto error;

    label = json_object_object_get(root, "key");
    if (!label)
        goto error;

    if (0 != strcmp (json_object_get_string(label), "slider"))
        goto error;

    label = json_object_object_get(root, "state");
    if (!label)
        goto error;

    if (0 == strcmp (json_object_get_string(label), "up"))
    {
        dm->m_sliderOpen = true;
    }
    else if (0 == strcmp (json_object_get_string(label), "down"))
    {
        dm->m_sliderOpen = false;
    }

error:

    token = LSMessageGetResponseToken (message);
       if (!LSCallCancel (sh, token, &lserror))
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (root)
        json_object_put(root);

    return true;
}

bool DisplayManager::batteryCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = false;

    // {"percent": integer}
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_1(REQUIRED(percent, integer)));

    DisplayManager *dm = (DisplayManager *)ctx;
    json_object* root = 0;
    const char* str = LSMessageGetPayload(message);
    if (str) {
    root = json_tokener_parse(str);
    result = (root);
    }

    if (result)
    {
        json_object* label = json_object_object_get(root, "percent");
        if (label) {
            int level = json_object_get_int(label);

            if (level != dm->m_batteryL) {
                dm->m_batteryL = level;
                // if the brightness is changed because of the
                // battery level changing, update it.
                dm->updateBrightness();
                dm->refreshGlance ("battery level");
            }
        }

        json_object_put(root);
    }

    return true;
}

bool DisplayManager::bootStatusCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = false;

    DisplayManager *dm = (DisplayManager*) ctx;
    json_object* root = 0, *label = 0;
    const char *state;

    const char* str = LSMessageGetPayload(message);
    if (str) {
        root = json_tokener_parse(str);
        result = (root);
    }

    if (result)
    {
        label = json_object_object_get(root, "state");
        if (label) {
            state = json_object_get_string(label);
            if (!strcmp(state, "normal"))
                dm->markBootFinished(true);
            else
                dm->markBootFinished(false);
        }
    }

    return true;
}

bool DisplayManager::usbDockCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"Charging": boolean, "DockConnected": boolean, "DockPower": false, "DockSerialNo": string, "USBConnected": boolean, "USBName": string, "Full": boolean}
    // "Full" (a full battery on a charger) is batteryd's newer field and is
    // not read here: "Charging" stays set on a full battery, so a dock is a
    // dock at 100% too. It is listed so that the signal still validates
    // where luna.conf turns schemaValidationOption on.
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_7(REQUIRED(Charging, boolean), REQUIRED(DockConnected, boolean), REQUIRED(DockPower, boolean), REQUIRED(DockSerialNo, string), REQUIRED(USBConnected, boolean), REQUIRED(USBName, string), OPTIONAL(Full, boolean)));

    DisplayManager *dm = (DisplayManager *)ctx;
    int32_t newState = dm->m_chargerConnected;

    bool usb = true;
    int event = DISPLAY_EVENT_NONE;

    json_object* label = 0;
    json_object* root = 0;
    const char* str = LSMessageGetPayload(message);
    bool charging = false;

    if (!str)
            goto error;

    root = json_tokener_parse(str);
    if (!root)
            goto error;

    label = json_object_object_get(root, "Charging");
    if (label) {
        charging = json_object_get_boolean (label);
    }

    label = json_object_object_get(root, "DockConnected");
    if (label) {
        bool dockConnected = json_object_get_boolean (label);
        if (dockConnected && charging) {
            newState |= CHARGER_INDUCTIVE;

            label = json_object_object_get(root, "DockSerialNo");
            if (label) {
                dm->m_puckId = json_object_get_string (label);
                if (dm->m_puckId == "NULL")
                    dm->m_puckId.clear();
            }

            if (dm->m_chargerConnected != newState)
            {
                event = DISPLAY_EVENT_INDUCTIVE_CHARGER_CONNECTED;
                dm->updateState (event);
            }
        }
        else if (dm->m_chargerConnected & CHARGER_INDUCTIVE) {
            newState &= ~(CHARGER_INDUCTIVE);
            dm->m_puckId.clear();

            if (dm->m_chargerConnected != newState)
            {
                event = DISPLAY_EVENT_INDUCTIVE_CHARGER_DISCONNECTED;
                dm->updateState (event);
            }
        }
    }

    label = json_object_object_get(root, "USBConnected");
    if (label) {
        bool usbConnected = json_object_get_boolean (label);
        if (usbConnected) {
            newState |= CHARGER_USB;
            if (dm->m_chargerConnected != newState
                    && !(dm->m_chargerConnected & CHARGER_INDUCTIVE))
            {
                event = DISPLAY_EVENT_USB_CHARGER_CONNECTED;
                dm->updateState (event);
            }
        }
        else {
            newState &= ~(CHARGER_USB);
            if (dm->m_chargerConnected != newState
                    && !(dm->m_chargerConnected & CHARGER_INDUCTIVE))
            {
                event = DISPLAY_EVENT_USB_CHARGER_DISCONNECTED;
                dm->updateState (event);
            }
        }
    }

    dm->m_chargerConnected = newState;
    dm->updateChargerDNAST ();
    dm->rearmInactivityTimer ();
    dm->updateBrightness ();
    dm->refreshGlance ("charger");

error:

    if (root)
        json_object_put(root);

    return true;
}
bool DisplayManager::chargerCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"type": string, "connected": boolean}
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_2(REQUIRED(type, string), REQUIRED(connected, boolean)));

    DisplayManager *dm = (DisplayManager *)ctx;
    int32_t newState = dm->m_chargerConnected;

    bool usb = true;
    int event = DISPLAY_EVENT_NONE;

    json_object* label = 0;
    json_object* root = 0;
    const char* str = LSMessageGetPayload(message);
    if (!str)
            goto error;

    root = json_tokener_parse(str);
    if (!root)
            goto error;

    label = json_object_object_get(root, "type");
    if (!label)
            goto error;

    if (0 == strcmp (json_object_get_string(label), "usb"))
    {
        usb = true;
    }
    else if (0 == strcmp (json_object_get_string(label), "inductive"))
    {
        usb = false;
    }
    else if (0 == strcmp (json_object_get_string(label), "none"))
    {
        // batteryd derives "type" from what powers the device right now,
        // so every disconnect arrives as type "none" / connected false.
        // Treat that as "no charger at all" instead of ignoring it, so the
        // charger bits cannot go stale if the USBDockStatus signal is lost.
        label = json_object_object_get(root, "connected");
        if (!label || json_object_get_boolean(label))
            goto error;

        newState = CHARGER_NONE;
        if (dm->m_chargerConnected & CHARGER_INDUCTIVE)
            event = DISPLAY_EVENT_INDUCTIVE_CHARGER_DISCONNECTED;
        else if (dm->m_chargerConnected & CHARGER_USB)
            event = DISPLAY_EVENT_USB_CHARGER_DISCONNECTED;
        goto apply;
    }
    else
    {
        goto error;
    }

    label = json_object_object_get(root, "connected");
    if (!label)
        goto error;

    if (json_object_get_boolean(label))
    {
        if (usb)
        {
            newState |= CHARGER_USB;

            if (dm->m_chargerConnected != newState)
            {
                event = DISPLAY_EVENT_USB_CHARGER_CONNECTED;
            }
        }
        else
        {
            newState |= CHARGER_INDUCTIVE;

            if (dm->m_chargerConnected != newState)
            {
                event = DISPLAY_EVENT_INDUCTIVE_CHARGER_CONNECTED;
            }
        }
    }
    else
    {
        if (usb)
        {
            newState &= ~(CHARGER_USB);

            if (dm->m_chargerConnected != newState)
            {
                event = DISPLAY_EVENT_USB_CHARGER_DISCONNECTED;
            }
        }
        else
        {
            newState &= ~(CHARGER_INDUCTIVE);

            if (dm->m_chargerConnected != newState)
            {
                event = DISPLAY_EVENT_INDUCTIVE_CHARGER_DISCONNECTED;
            }
        }
    }

apply:
    dm->m_chargerConnected = newState;

    if (DISPLAY_EVENT_NONE != event)
        dm->updateState (event);

    dm->updateChargerDNAST ();
    dm->rearmInactivityTimer ();
    dm->updateBrightness ();
    dm->refreshGlance ("charger");

error:

    if (root)
        json_object_put(root);

    return true;
}

/*!
\page com_palm_display_control
\n
\section com_palm_display_control_set_state setState

\e Private.

com.palm.display/control/setState

Set the state of the display.

\subsection com_palm_display_control_set_state_syntax Syntax:
\code
{
    "state": string
}
\endcode

\param state The state to which the display is set. Can be:
\li on
\li dimmed
\li off
\li unlock
\li dock
\li undock
\param token For "unlock" while a passcode is set: the unlockToken that
       com.palm.systemmanager/matchDevicePasscode gave this caller. It is
       spent through com.webos.service.auth/consumeUnlockToken before the
       display unlocks, and the reply waits for that. Without it, or with
       one that is not good, the unlock is refused.

\subsection com_palm_display_control_set_state_returns Returns:
\code
{
    "returnValue": boolean,
    "errorText": string
}
\endcode

\param

\subsection com_palm_display_control_set_state_examples Examples:
\code
luna-send -n 1 -f luna://com.palm.display/control/setState '{ "state": "dock" }'
\endcode

Example response for a succesful call:
\code
{
    "returnValue": true
}
\endcode

Example response for a failed call:
\code
{
    "returnValue": false,
    "errorText": "call failed"
}
\endcode
*/
bool DisplayManager::controlSetState(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"state" : string, "token": string}; token only for "unlock"
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_2(REQUIRED(state, string), OPTIONAL(token, string)));

    bool result = false;
    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;
    json_object* root = 0;
    const char* value = 0;
    const char* str = LSMessageGetPayload(message);
    if (!str)
        goto send;
    root = json_tokener_parse(str);
    if (!root)
        goto send;

    value = json_object_get_string(json_object_object_get(root, "state"));
    if (!value)
        goto send;


    result = true;
    if (0 == strcmp (value, "on"))
    {
        g_message ("%s: calling on() from %s", __PRETTY_FUNCTION__, LSMessageGetApplicationID (message));
        if (dm->currentState() != DisplayStateDockMode)
            dm->on ();
        else
            g_message ("%s: ignoring call to go on() in nightstand mode", __PRETTY_FUNCTION__);
    }
    else if (0 == strcmp (value, "dimmed"))
    {
        g_message ("%s: calling dim()", __PRETTY_FUNCTION__);
        dm->dim ();
    }
    else if (0 == strcmp (value, "off"))
    {
        g_message ("%s: calling off()", __PRETTY_FUNCTION__);
        dm->off ();
    }
    else if (0 == strcmp (value, "unlock"))
    {
        if (dm->unlockRequiresToken())
        {
            // Answered once luna-authmanager has spent the token.
            const char* errorText = NULL;
            if (dm->requestTokenUnlock(sh, message, root, true, errorText))
            {
                json_object_put(root);
                return true;
            }
            g_warning ("%s: unlock refused: %s", __PRETTY_FUNCTION__, errorText);
            result = false;
        }
        else
        {
            g_message ("%s: calling unlock()", __PRETTY_FUNCTION__);
            dm->on ();
            dm->unlock ();
        }
    }
    else if (0 == strcmp (value, "dock"))
    {
        g_message ("%s: calling dock()", __PRETTY_FUNCTION__);
        dm->dock ();
    }
    else if (0 == strcmp (value, "undock"))
    {
        g_message ("%s: calling undock()", __PRETTY_FUNCTION__);
        dm->undock ();
    }
    else
    {
        result = false;
    }

send:

    if (result)
        result = LSMessageReply(sh, message, "{\"returnValue\":true}", &lserror);
    else
        result = LSMessageReply(sh, message, "{\"returnValue\":false,\"errorText\":\"call failed\"}", &lserror);

    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (root)
        json_object_put(root);

    return true;
}

#if 0
bool DisplayManager::controlCallStatus(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    bool result = false;
    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;
    json_object* root = 0;
    const char* value = 0;
    const char* str = LSMessageGetPayload(message);
    if (!str)
        goto send;
    root = json_tokener_parse(str);
    if (!root)
        goto send;

    value = json_object_get_string(json_object_object_get(root, "state"));

    result = true;
    if (0 == strcmp (value, "on"))
    {
        // set the flags for onCall
        if (!dm->m_onCall) {
            dm->m_onCall = true;
            dm->m_lastEvent = Time::curTimeMs();
            dm->updateState (DISPLAY_EVENT_ON_CALL);
            dm->rearmInactivityTimer ();
        }
        // check if the audio is on the front speaker and start proximity sensor
    }
    else if (0 == strcmp (value, "off"))
    {
        if (dm->m_onCall) {
            dm->m_onCall = false;
            dm->m_lastEvent = Time::curTimeMs();
            dm->updateState (DISPLAY_EVENT_OFF_CALL);
            dm->rearmInactivityTimer ();
        }
        // if prox sensor was enabled, turn it off and turn display on
    }
    else
    {
        result = false;
    }

send:

    if (result)
        result = LSMessageReply(sh, message, "{\"returnValue\":true}", &lserror);
    else
        result = LSMessageReply(sh, message, "{\"returnValue\":false,\"errorText\":\"call failed\"}", &lserror);

    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (root)
        json_object_put(root);

    return true;
}
#endif

bool DisplayManager::cancelSubscription(LSHandle *sh, LSMessage *message, void *ctx)
{
    // A shell that confirmed its glance draws has gone: not waited for any
    // more, and a wait for it now ends.
    if (0 == strcmp (LSMessageGetMethod(message), "glanceDrawn") &&
        0 == strcmp (LSMessageGetCategory(message), "/control"))
    {
        DisplayManager *dm = (DisplayManager *)ctx;
        if (dm->m_glanceDrawers > 0)
            dm->m_glanceDrawers--;
        if (dm->m_glanceDrawers == 0 && dm->m_glanceDrawTimer->running())
        {
            dm->stopGlanceDrawWait ();
            if (!dm->m_displayOn)
                dm->backlightOff ();
        }
        else if (dm->m_glanceDrawers == 0 && !dm->m_glanceFaceDrawn)
        {
            dm->glanceFaceDrawn ();
        }
        return true;
    }

    // {"requestBlock": boolean, "client": string, "powerKeyBlock": boolean, "proximityEnabled": boolean}
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_4(REQUIRED(requestBlock, boolean), REQUIRED(client, string), REQUIRED(powerKeyBlock, boolean), REQUIRED(proximityEnabled, boolean)));

    g_debug("%s: category %s, method %s", __PRETTY_FUNCTION__, LSMessageGetCategory(message), LSMessageGetMethod(message));
    DisplayManager *dm = (DisplayManager *)ctx;

    if (0 == strcmp (LSMessageGetMethod(message), "setProperty") &&
        0 == strcmp (LSMessageGetCategory(message), "/control"))
    {

        // deterimne it if for DNAST or PKBSK
        const char* str = LSMessageGetPayload(message);
        if (!str)
            return true;
        json_object* root = json_tokener_parse(str);
        if (!root)
            return true;

        bool value = json_object_get_boolean(json_object_object_get(root, "requestBlock"));
        if (value)
        {
            const char *client = json_object_get_string(json_object_object_get(root, "client"));
            if (client)
            {
                gchar *clientID = g_strdup_printf ("%s-%s", client, LSMessageGetSender(message));
                dm->popDNAST (clientID);
                g_free (clientID);
            }
        }

        value = json_object_get_boolean(json_object_object_get(root, "powerKeyBlock"));
        if (value)
        {
            const char *client = json_object_get_string(json_object_object_get(root, "client"));
            if (client)
            {
                dm->m_blockedPowerKey--;
                if (dm->m_blockedPowerKey < 0)
                {
                    // correct the value. should never be 0.
                    dm->m_blockedPowerKey = 0;
                    g_warning ("%s: m_blockedPowerKey was < 0, corrected now", __FUNCTION__);
                }
            }
        }

        value = json_object_get_boolean(json_object_object_get(root, "proximityEnabled"));
        if (value)
        {
            const char *client = json_object_get_string(json_object_object_get(root, "client"));
            if (client)
            {
                dm->m_proximityCount--;
                if (dm->m_proximityCount < 0)
                {
                    // correct the value. should never be 0.
                    dm->m_proximityCount = 0;
                    g_warning ("%s: m_proximityCount was < 0, corrected now", __FUNCTION__);
                }
                if (0 == dm->m_proximityCount && dm->currentState() != DisplayStateOffOnCall)
                {
                    dm->proximityOff ();
                }
            }
        }

        json_object_put(root);
    }

    return true;
}

bool DisplayManager::notifySubscribers(int type, sptr<Event> event)
{
    // notify all the subscribers of changes to the system
    // like state changes or DNAST mode

    LSError lserror;
    LSErrorInit(&lserror);
    bool result;
    bool isPublic = false;

    gchar *notification = NULL;

    switch (type)
    {
        case DISPLAY_EVENT_ON:
            isPublic = true;
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"displayOn\"}");
            break;
        case DISPLAY_EVENT_DOCKMODE:
            isPublic = true;
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"displayOn\",\"dockMode\":true}");
            break;
        case DISPLAY_EVENT_DIMMED:
            isPublic = true;
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"displayDimmed\"}");
            break;
        case DISPLAY_EVENT_OFF:
            isPublic = true;
            // The shell draws the glance on this; see waitForGlanceDraw().
            m_glanceDrawn = false;
            m_glanceFaceDrawn = false;
            // "glance": the panel stays lit in its low-power mode for the
            // shell's glance, instead of going dark.
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"displayOff\",\"glance\":%s}",
                                            glanceWanted() ? "true" : "false");
            break;
        case DISPLAY_EVENT_GLANCE_TICK:
            isPublic = true;
            // A minute has turned with the glance up: the shell redraws it.
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"glanceTick\"}");
            break;
        case DISPLAY_EVENT_TIMEOUTS:
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"changedTimeout\",\"timeout\":%i}",
                    (m_totalTimeout) / 1000);
            break;
        case DISPLAY_EVENT_PUSH_DNAST:
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"blockedDisplay\"}");
            break;
        case DISPLAY_EVENT_POP_DNAST:
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"unblockedDisplay\"}");
            break;
        case DISPLAY_EVENT_ACTIVE:
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"displayActive\"}");
            break;
        case DISPLAY_EVENT_INACTIVE:
            notification = g_strdup_printf ("{\"returnValue\":true,\"event\":\"displayInactive\"}");
            break;
        case DISPLAY_EVENT_REQUEST:
        default:
            g_debug("%s: Ignored: %d", __PRETTY_FUNCTION__, type);
            break;
    }

    if (notification)
    {
        g_debug("%s: %s", __PRETTY_FUNCTION__, notification);
        // Post all events to private bus
        result = LSSubscriptionPost (m_service, "/control", "status", notification, &lserror);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }

        // Only a subset of the events go onto the public bus
        if (isPublic)
        {
            result = LSSubscriptionPost (m_service, "/", "status", notification, &lserror);
            if (!result)
            {
                LSErrorPrint (&lserror, stderr);
                LSErrorFree (&lserror);
            }
        }

        g_free (notification);
    }

    return true;
}

bool DisplayManager::updateTimeout(int timeoutInMs)
{
    bool success = setTimeout(timeoutInMs);
    if (!success)
        return false;

    // save to luna-prefs
    LSError lserror;
    LSErrorInit(&lserror);
    gchar* payload = g_strdup_printf("{\"appId\":\"com.palm.display\",\"key\":\"timeout\",\"value\":{\"timeout\":%i}}",
                                     (m_totalTimeout) / 1000);
    success = LSCallOneReply (m_service, URI_PREFS_SET, payload, NULL, NULL, NULL, &lserror);
    if (!success) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }
    g_free(payload);
    return success;
}

bool DisplayManager::setTimeout (int timeoutInMs)
{
    if (timeoutInMs <= 0) {
        timeoutInMs = DEFAULT_TIMEOUT * 1000;
    }

    // In 64 bits: twice the largest timeout an int holds does not fit one.
    m_dimTimeout = (int32_t) (((int64_t) timeoutInMs * 2) / 3);
    m_offTimeout = timeoutInMs / 3;
    m_totalTimeout = timeoutInMs;

    notifySubscribers (DISPLAY_EVENT_TIMEOUTS);

    m_currentState->startInactivityTimer();
    // the watchdog period follows the off timeout
    if (m_watchdog)
        m_watchdog->start (watchdogPeriod());
    return true;
}

/*!
\page com_palm_display_control
\n
\section com_palm_display_control_get_property getProperty

\e Private.

com.palm.display/control/getProperty

Get display properties.

\subsection com_palm_display_control_get_property_syntax Syntax:
\code
{
    "properties": [string array]
}
\endcode

\param properties List of properties to get, can include one or more of the following:
\li requestBlock
\li powerKeyBlock
\li timeout
\li maximumBrightness
\li onWhenConnected
\li proximityEnabled
\li tapToWake
\li tapToWakeSupported (read only: whether this device's touch panel has a wake gesture)
\li glance
\li glanceSupported (read only: whether this device's panel has a low-power mode to show the glance in)
\li glanceTimeout

\subsection com_palm_display_control_get_property_returns Returns:
\code
{
    "returnValue": boolean,
    "<property name>": <value>,
    ...
    "<property name>": <value>,
    "errorCode": int,
    "errorText": string
}
\endcode

\param returnValue Indicates if the call was succesful.
\param errorCode Code for the error if call was not succesful.
\param errorText Describes the error if call was not succesful.

\subsection com_palm_display_control_get_property_examples Examples:
\code
luna-send -n 1 -f luna://com.palm.display/control/getProperty '{ "properties": ["maximumBrightness", "timeout", "requestBlock", "onWhenConnected" ] } '

Pass "subscribe": true to be told when a property changes afterwards instead of
polling for it. The reply carries "subscribed", and each later change arrives as
a further reply on the same call:

\code
luna-send -i -f luna://com.palm.display/control/getProperty '{ "properties": ["maximumBrightness"], "subscribe": true }'

{ "returnValue": true, "subscribed": true, "maximumBrightness": 75 }
{ "returnValue": true, "subscribed": true, "maximumBrightness": 40 }
\endcode

Subscribers are keyed on the method, not on the properties they asked for, so a
subscriber hears about any property that has a notifier - currently
maximumBrightness.
\endcode

Example response for a succesful call:
\code
{
    "returnValue": true,
    "maximumBrightness": 75,
    "timeout": 120,
    "requestBlock": false,
    "onWhenConnected": false
}
\endcode

Example response for a failed call:
\code
{
    "returnValue": false,
    "errorCode": 1,
    "errorText": "failed to get property"
}
\endcode
*/
bool DisplayManager::controlGetProperty(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"properties": array}
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_2(REQUIRED(properties, array), REQUIRED(subscribe, boolean)));

    bool result = true;
    bool subscribed = false;
    const char* str = LSMessageGetPayload(message);
    json_object* root = 0;
    json_object* array = 0;
    json_object* reply = 0;

    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;

    reply = json_object_new_object();

    if (!str) {
        result = false;
        goto done;
    }
    root = json_tokener_parse(str);
    if (!root) {
        result = false;
        goto done;
    }

    json_object_object_add(reply, "returnValue", json_object_new_boolean(true));

    // Subscribe for later changes. Callers had no way to hear about a value
    // changing underneath them - luna-next-cardshell's brightness slider polled
    // com.palm.display every 15 s for exactly this reason, and that poll fought
    // the user's own gesture. Subscribers are keyed on the method rather than on
    // the individual properties asked for, so a subscriber is told about any
    // property that grows a notifier; today that is maximumBrightness, posted
    // from slotPostMaximumBrightness().
    if (LSMessageIsSubscription(message))
    {
        if (!LSSubscriptionProcess(sh, message, &subscribed, &lserror))
        {
            LSErrorPrint(&lserror, stderr);
            LSErrorFree(&lserror);
            subscribed = false;
        }
    }
    json_object_object_add(reply, "subscribed", json_object_new_boolean(subscribed));

    result = false;

    array = json_object_object_get(root, "properties");
    if (!array || !json_object_is_type(array, json_type_array))
        goto done;

    for (size_t i=0; i<json_object_array_length(array); i++) {

        const char* property = json_object_get_string(json_object_array_get_idx(array, i));
        if (!property)
            continue;

        g_debug ("%s: (%zu) %s", __FUNCTION__, i, property);

        if (0 == strcmp (property, "requestBlock"))
        {
            result = true;
            json_object_object_add(reply, "requestBlock", json_object_new_boolean(dm->m_dnast > 0));
        }
        else if (0 == strcmp (property, "powerKeyBlock"))
        {
            result = true;
            json_object_object_add(reply, "powerKeyBlock", json_object_new_boolean(dm->m_blockedPowerKey > 0));
        }
        else if (0 == strcmp (property, "timeout"))
        {
            result = true;
            json_object_object_add(reply, "timeout", json_object_new_int( (dm->m_totalTimeout) / 1000));
        }
        else if (0 == strcmp (property, "maximumBrightness"))
        {
            result = true;
            json_object_object_add(reply, "maximumBrightness", json_object_new_int(dm->m_maxBrightness));
        }
        else if (0 == strcmp (property, "onWhenConnected"))
        {
            result = true;
            json_object_object_add(reply, "onWhenConnected", json_object_new_boolean(dm->m_onWhenConnected));
        }
        else if (0 == strcmp (property, "proximityEnabled"))
        {
            result = true;
            json_object_object_add(reply, "proximityEnabled", json_object_new_boolean(dm->m_proximityCount > 0));
        }
        else if (0 == strcmp (property, "tapToWake"))
        {
            result = true;
            json_object_object_add(reply, "tapToWake", json_object_new_boolean(dm->m_tapToWake));
        }
        else if (0 == strcmp (property, "tapToWakeSupported"))
        {
            result = true;
            json_object_object_add(reply, "tapToWakeSupported", json_object_new_boolean(dm->m_tapToWakeSupported));
        }
        else if (0 == strcmp (property, "glance"))
        {
            result = true;
            json_object_object_add(reply, "glance", json_object_new_boolean(dm->m_glance));
        }
        else if (0 == strcmp (property, "glanceSupported"))
        {
            result = true;
            json_object_object_add(reply, "glanceSupported", json_object_new_boolean(dm->m_glanceSupported));
        }
        else if (0 == strcmp (property, "glanceTimeout"))
        {
            result = true;
            json_object_object_add(reply, "glanceTimeout", json_object_new_int(dm->m_glanceTimeout));
        }
    }

done:

    if (result)
        result = LSMessageReply(sh, message, json_object_to_json_string(reply), &lserror);
    else
        result = LSMessageReply(sh, message, "{\"returnValue\":false,\"errorCode\":1,\"errorText\":\"failed to get property\"}", &lserror);

    if (reply)
    json_object_put(reply);
    // The request: leaked on every call, and the card shell's brightness
    // slider calls this.
    if (root)
        json_object_put(root);

    if(!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    return true;
}


// A number, as the property's value: json-c reads a string, a boolean or
// null as 0 (or parses "60" as 60), which would be stored as if asked for.
static bool isJsonNumber(json_object* o)
{
    return json_object_is_type(o, json_type_int) || json_object_is_type(o, json_type_double);
}
/*!
\page com_palm_display_control
\n
\section com_palm_display_control_set_property setProperty

\e Private.

com.palm.display/control/setProperty

Set display properties.

\subsection com_palm_display_control_set_property_syntax Syntax:
\code
{
    "requestBlock": boolean,
    "client": string,
    "powerKeyBlock": boolean,
    "timeout": integer,
    "onWhenConnected": boolean,
    "maximumBrightness": integer,
    "proximityEnabled": boolean,
    "tapToWake": boolean,
    "glance": boolean,
    "glanceTimeout": integer
}
\endcode

\param requestBlock Block changes of display state. Requires \e client parameter to be set.
\param client Client ID.
\param powerKeyBlock Block the power key. Requires \e client parameter to be set.
\param timeout Timeout in seconds for the display to turn off.
\param onWhenConnected Should the display remain on while any charger (USB, wall or dock) is connected to the device.
\param maximumBrightness Display maximum brightness.
\param proximityEnabled Toggle proximity sensor. Requires \e client parameter to be set.
\param tapToWake Light the display at a double tap on it while it is off. Refused where getProperty says tapToWakeSupported is false.
\param glance With the display off, keep the panel lit in its low-power mode at a low brightness, for the shell to show a clock on, instead of powering it down. Refused where getProperty says glanceSupported is false.
\param glanceTimeout Seconds the glance stays up after the display went off, after which the panel powers down until the display is next on. 0: as long as the display is off.

\subsection com_palm_display_control_set_property_returns Returns:
\code
{
    "returnValue": boolean,
    "errorCode": int,
    "errorText": string
}
\endcode

\param returnValue Indicates if the call was succesful.
\param errorCode Code for the error if call was not succesful.
\param errorText Describes the error if call was not succesful.

\subsection com_palm_display_control_set_property_examples Examples:
\code
luna-send -n 1 -f luna://com.palm.display/control/setProperty '{ "timeout": 140 }'
\endcode

Example response for a succesful call:
\code
{
    "returnValue": true
}
\endcode

Example response for a failed call:
\code
{
    "returnValue": false,
    "errorCode": 22,
    "errorText": "'powerKeyBlock' needs 'client' string"
}
\endcode
*/
bool DisplayManager::controlSetProperty(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"requestBlock": boolean, "client": string, "powerKeyBlock": boolean, "timeout": integer, "onWhenConnected": boolean, "maximumBrightness": integer, "proximityEnabled": boolean, "tapToWake": boolean, "glance": boolean, "glanceTimeout": integer }
    VALIDATE_SCHEMA_AND_RETURN(sh,
                               message,
                               SCHEMA_8(REQUIRED(requestBlock, boolean), REQUIRED(client, string), REQUIRED(powerKeyBlock, boolean), REQUIRED(timeout, integer), REQUIRED(onWhenConnected, boolean), REQUIRED(maximumBrightness, integer), REQUIRED(proximityEnabled, boolean), SET_PROPERTY_WAKE_PROPERTIES));

    bool result = false;
    const char* str = LSMessageGetPayload(message);
    json_object* root = 0;
    json_object* label = 0;
    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;
    const char *errorText = NULL;
    int errorCode = 0;

    int timeout = -1;
    bool onWhenConnected = true;
    int32_t mbr = 0;

    // Every step below either succeeds or answers with its error at once:
    // a failure used to be overwritten by the next property's success, and
    // the client told returnValue true.
    errorCode = 3;
    errorText = "payload is not a JSON object";
    if (!str)
        goto done;
    root = json_tokener_parse(str);
    if (!root || !json_object_is_type(root, json_type_object))
        goto done;
    errorCode = 0;
    errorText = NULL;
    result = true;

    label = json_object_object_get(root, "requestBlock");
    if (json_object_get_boolean(label))
    {
        const char *client = json_object_get_string(json_object_object_get(root, "client"));
        if (!client)
        {
                errorCode = 22;
                errorText = "'requestBlock' needs 'client' string";
                result = false;
                goto done;
        }

        result = LSSubscriptionAdd (sh, DNAST_SUBSCRIPTION_KEY, message, &lserror);
        if(!result)
        {
            errorCode = 25;
            errorText = "failed to subscribe";
            LSErrorFree (&lserror);
            goto done;
        }
        else
        {
            gchar *clientID = g_strdup_printf ("%s-%s", client, LSMessageGetSender(message));
            dm->pushDNAST (clientID);
            g_free (clientID);
        }
    }

    label = json_object_object_get(root, "powerKeyBlock");
    if (json_object_get_boolean(label))
    {
        const char *client = json_object_get_string(json_object_object_get(root, "client"));
        if (!client)
        {
                errorCode = 22;
                errorText = "'powerKeyBlock' needs 'client' string";
                result = false;
                goto done;
        }

        result = LSSubscriptionAdd (sh, POWER_KEY_BLOCK_SUBSCRIPTION_KEY, message, &lserror);
        if(!result)
        {
            errorCode = 25;
            errorText = "failed to subscribe";
            LSErrorFree (&lserror);
            goto done;
        }
        else
        {
            dm->m_blockedPowerKey++;
        }
    }

    label = json_object_object_get(root, "timeout");
    if (label && !isJsonNumber(label)) {
        errorCode = 43;
        errorText = "'timeout' must be a number of seconds";
        result = false;
        goto done;
    }
    timeout = json_object_get_int(label);
    if (label && timeout != -1)
    {
        // Seconds, kept in milliseconds. -1 leaves the timeout as it is and
        // 0 is the default; anything else below that has no meaning and is
        // refused. Too long is the longest there is: more than an int holds
        // once multiplied used to wrap (signed overflow) and land on the
        // default timeout without a word.
        if (timeout < 0) {
            errorCode = 43;
            errorText = "failed to set timeout values";
            result = false;
            goto done;
        }
        if (timeout > INT_MAX / 1000)
            timeout = INT_MAX / 1000;
        result = dm->updateTimeout(timeout * 1000);
        if (!result) {
            errorCode = 43;
            errorText = "failed to set timeout values";
            result = false;
            goto done;
        }
    }

    label = json_object_object_get(root, "onWhenConnected");
    if (label)
    {
        onWhenConnected = json_object_get_boolean(label);
        // store the setting in the preferences.
        gchar *blah = g_strdup_printf ("{\"appId\":\"com.palm.display\",\"key\":\"onWhenConnected\",\"value\":{\"onWhenConnected\":%s}}",
                onWhenConnected ? "true" : "false");
        result = LSCallOneReply  (sh, URI_PREFS_SET, blah, NULL, NULL, NULL, &lserror);
        g_free (blah);

        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
            errorCode = 33;
            errorText = "could not store 'onWhenConnected' in preferences";
            goto done;
        }

        // the value is changing from what it was before
        if (dm->m_onWhenConnected != onWhenConnected)
        {
            dm->m_onWhenConnected = onWhenConnected;
            // apply (or drop) the "stay on while charging" hold right away
            // if a charger is currently connected
            dm->updateChargerDNAST ();
        }
    }

    label = json_object_object_get(root, "maximumBrightness");
    if (label && !isJsonNumber(label)) {
        errorCode = 53;
        errorText = "'maximumBrightness' must be a number";
        result = false;
        goto done;
    }
    // Out of range is taken as the nearest end: below the minimum is the
    // minimum, above 100 is 100 (setMaximumBrightness bounds it).
    mbr = json_object_get_int(label);
    if (label)
    {
        // Subscribers are told by setMaximumBrightness, with the value it
        // kept rather than the one asked for.
        result = dm->setMaximumBrightness (mbr);
        if(!result) {
            errorCode = 54;
            errorText = "failed to store maximumBrightness in preferences";
            goto done;
        }
    }

    label = json_object_object_get(root, "tapToWake");
    if (label)
    {
        if (!json_object_is_type(label, json_type_boolean)) {
            errorCode = 55;
            errorText = "'tapToWake' must be a boolean";
            result = false;
            goto done;
        }
        // Switching it off is always fine; switching it on needs a panel
        // that has the gesture.
        if (json_object_get_boolean(label) && !dm->m_tapToWakeSupported) {
            errorCode = 56;
            errorText = "'tapToWake' is not supported on this device";
            result = false;
            goto done;
        }
        result = dm->setTapToWake (json_object_get_boolean(label));
        if (!result) {
            errorCode = 57;
            errorText = "failed to store tapToWake in preferences";
            goto done;
        }
    }

    label = json_object_object_get(root, "glance");
    if (label)
    {
        if (!json_object_is_type(label, json_type_boolean)) {
            errorCode = 58;
            errorText = "'glance' must be a boolean";
            result = false;
            goto done;
        }
        // Switching it off is always fine; switching it on needs a panel
        // with a low-power mode.
        if (json_object_get_boolean(label) && !dm->m_glanceSupported) {
            errorCode = 59;
            errorText = "'glance' is not supported on this device";
            result = false;
            goto done;
        }
        result = dm->setGlance (json_object_get_boolean(label));
        if (!result) {
            errorCode = 60;
            errorText = "failed to store glance in preferences";
            goto done;
        }
    }

    label = json_object_object_get(root, "glanceTimeout");
    if (label)
    {
        if (!json_object_is_type(label, json_type_int) || json_object_get_int(label) < 0) {
            errorCode = 61;
            errorText = "'glanceTimeout' must be a number of seconds, 0 or more";
            result = false;
            goto done;
        }
        result = dm->setGlanceTimeout (json_object_get_int(label));
        if (!result) {
            errorCode = 62;
            errorText = "failed to store glanceTimeout in preferences";
            goto done;
        }
    }

    label = json_object_object_get(root, "proximityEnabled");
    if (json_object_get_boolean(label))
    {
        const char *client = json_object_get_string(json_object_object_get(root, "client"));
        if (!client)
        {
                errorCode = 22;
                errorText = "'proximityEnabled' needs 'client' string";
                result = false;
                goto done;
        }

        result = LSSubscriptionAdd (sh, PROXIMITY_SUBSCRIPTION_KEY, message, &lserror);
        if(!result)
        {
            errorCode = 25;
            errorText = "failed to subscribe";
            LSErrorFree (&lserror);
            goto done;
        }
        else
        {
            if (0 == dm->m_proximityCount)
                dm->proximityOn ();

            dm->m_proximityCount++;
        }
    }

done:

    if (result)
        result = LSMessageReply(sh, message, "{\"returnValue\":true}", &lserror);
    else
    {
        gchar *r = g_strdup_printf ("{\"returnValue\":false,\"errorCode\":%i,\"errorText\":\"%s\"}", errorCode, errorText);
        result = LSMessageReply(sh, message, r, &lserror);
        g_free (r);
    }
    if(!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (root)
        json_object_put(root);

    return true;
}


/*
 * Returns the max allowed brightness of the CoreNavi lights. (0-100)
 */
uint32_t DisplayManager::getCoreNaviBrightness()
{
    if (DeviceInfo::instance()->coreNaviButton()) {
    // Only castle ALS is bust
    int region = m_als->getCurrentRegion ();

    switch (region)
    {
        case ALS_REGION_OUTDOOR:
        case ALS_REGION_SUNNY:
        return 100;
        break;
        case ALS_REGION_UNDEFINED:
        case ALS_REGION_DARK:
        case ALS_REGION_DIM:
        default:
        return 25;
        break;
    }
    }
    else {
    if (currentState() == DisplayStateOn
        || currentState() == DisplayStateOnLocked
        || currentState() == DisplayStateOnPuck)
        return Settings::LunaSettings()->coreNaviScaler * getDisplayBrightness() / 100;
    else if (currentState() == DisplayStateDim
        || currentState() == DisplayStateDockMode)
        return MINIMUM_DIMMED_BRIGHTNESS;
    else
        return 0;
    }

}
/* the following function defines the levels of
 * backlight britness using current system state
 * including factors like battery level and
 * ambient light sensor (soming soon to  a
 * pre near you
 */
int32_t DisplayManager::getDisplayBrightness()
{
    // Set display to max brightness when in minimal mode.
    if (Settings::LunaSettings()->uiType == Settings::UI_MINIMAL) {
        g_message ("UI is in minimal mode, setting to max brightness");
        return 100;
    }

    int b = m_maxBrightness;

    if (m_chargerConnected == CHARGER_NONE)
    {
    // since there is no charger adjust the level
    // of brightness if battery is low
    if (m_batteryL < 30)
        b -= 5;
    if (m_batteryL < 20)
        b -= 5;
    if (m_batteryL < 10)
        b -= 10;
    }

    if (Preferences::instance()->isAlsEnabled()) {
        int region = m_als->getCurrentRegion ();

        // No reading yet: start dim and let the first reading raise it.
        if (m_als->awaitingReading ())
            region = ALS_REGION_DARK;

        switch (region)
        {
        case ALS_REGION_OUTDOOR:
        case ALS_REGION_SUNNY:
            b = Settings::LunaSettings()->backlightOutdoorScale * b / 100;
            break;
        case ALS_REGION_DIM:
            b = Settings::LunaSettings()->backlightDimScale * b / 100;
            break;
        case ALS_REGION_DARK:
            b = Settings::LunaSettings()->backlightDarkScale * b / 100;
            break;
        default:
            // for all other cases, we use b directly
            break;
        }
    }

    if (b < MINIMUM_ON_BRIGHTNESS)
    b = MINIMUM_ON_BRIGHTNESS;

    if (b > 100)
    b = 100;

    if (b < 0)
    b = 0;

    return b;
}


int32_t DisplayManager::getKeypadBrightness()
{
    int b = m_maxBrightness;

    if (m_hasSlider && !m_sliderOpen)
        return 0;

    if (currentState() == DisplayStateOff
        || currentState() == DisplayStateOffOnCall
        || currentState() == DisplayStateDim
        || currentState() == DisplayStateDockMode)
        return 0;

    if (m_chargerConnected == CHARGER_NONE)
    {
       // since there is no charger adjust the level
       // of brightness if battery is low
        if (m_batteryL < 30)
            b -= 5;
        if (m_batteryL < 20)
            b -= 5;
        if (m_batteryL < 10)
            b -= 10;
    }

    /* The sensor only decides anything when the user asked for automatic
     * brightness, because that is also what decides whether it runs at all:
     * displayOn() starts it only when the preference is set and m_alsDisabled is
     * clear, so with either against us getCurrentRegion() is either never
     * updated or the value it held when the sensor last stopped. Acting on that
     * would dim the keys for a light level nobody measured.
     *
     * (getDisplayBrightness() gates on the preference alone and has the same
     * staleness question against m_alsDisabled. Left as it is rather than
     * changed from here, where the keypad is the subject.)
     */
    if (m_als && Preferences::instance()->isAlsEnabled() && !m_alsDisabled)
    {
        switch (m_als->getCurrentRegion ())
        {
            case ALS_REGION_OUTDOOR:
            case ALS_REGION_SUNNY:
                b = 0;
                break;
            case ALS_REGION_INDOOR:
                b = KEYPAD_INDOOR_SCALE * b / 100;
                break;
            case ALS_REGION_DIM:
                b = KEYPAD_DIM_SCALE * b / 100;
                break;
            case ALS_REGION_DARK:
                b = KEYPAD_DARK_SCALE * b / 100;
                break;
            default:
                /* ALS_REGION_UNDEFINED: no reading yet, or the sensor was
                 * switched off by a subscriber, which forces this region. The
                 * keys come on at the user's brightness and settle when the
                 * first real region arrives. */
                break;
        }
    }

    if (b > 100)
    b = 100;

    if (b < 0)
    b = 0;

    return b;
}

bool DisplayManager::updateBrightness ()
{
    m_currentState->handleEvent (DisplayEventUpdateBrightness);
    return true;

}

bool DisplayManager::setMaximumBrightness (int maxBrightness, bool save)
{
    int result = true;

    maxBrightness = qBound(MINIMUM_ON_BRIGHTNESS, maxBrightness, 100);

    // The new value is kept whatever the display is doing: in the other
    // states (the lock screen, dimmed, off) the state applies it, now or
    // when it next lights the panel. Keeping it only while On used to drop
    // it, and then store the old value as if it had been asked for.
    if (maxBrightness != m_maxBrightness)
    {
        m_maxBrightness = maxBrightness;

        if(currentState() == DisplayStateOn
            || currentState() == DisplayStateOnPuck
            || currentState() == DisplayStateDockMode) {
            // update the brightness directly
            backlightOn (getDisplayBrightness(), getKeypadBrightness());
            // update navi brightness
            // // CoreNaviManager::instance()->updateBrightness (getCoreNaviBrightness());
        }
        else {
            updateBrightness ();
        }

        Q_EMIT signalDisplayMaxBrightnessChanged(maxBrightness);
    }

    if(save) {
        LSError lserror;
        LSErrorInit(&lserror);
       // send a call to set a new value
        gchar *blah = g_strdup_printf ("{\"appId\":\"com.palm.display\",\"key\":\"maximumBrightness\",\"value\":{\"maximumBrightness\":%i}}", m_maxBrightness);
        result = LSCallOneReply  (m_service, URI_PREFS_SET, blah, NULL, NULL, NULL, &lserror);
        g_free (blah);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }
    return result;
}

/*!
\page com_palm_display
\n
\section com_palm_display_status status

\e Public.

com.palm.display/status

Get the status of the display.

\subsection com_palm_display_status_syntax Syntax:
\code
{
    "subscribe": boolean
}
\endcode

\param subscribe Subscribe for updates.

\subsection com_palm_display_status_returns Returns:
\code
{
    "returnValue": boolean,
    "event": string,
    "state": string,
    "subscribed": boolean
}
\endcode

\param returnValue Indicates if the call was succesful.
\param event Event that triggered this call. With the display off and the glance up (\e glance true on "displayOff"), "glanceTick" comes at each minute, for the shell to redraw the glance; the device is woken for it.
\param state State of the display. "Undefined", "dimmed", "off" or "on".
\param subscribed True if subscribed for updates.

Example response for a succesful call:
\code
{
    "returnValue": true,
    "event": "request",
    "state": "off",
    "subscribed": false
}
\endcode
*/

/*!
\page com_palm_display_control
\n
\section com_palm_display_control_status status

\e Private.

com.palm.display/control/status

Get the status of the display.

\subsection com_palm_display_control_status_syntax Syntax:
\code
{
    "subscribe": boolean
}
\endcode

\param subscribe Subscribe for updates.

\subsection com_palm_display_control_status_returns Returns:
\code
{
    "returnValue": boolean,
    "event": string,
    "state": string,
    "timeout": int,
    "blockDisplay": string,
    "active": boolean,
    "subscribed": boolean
}
\endcode

\param returnValue Indicates if the call was succesful.
\param event Event that triggered this call. With the display off and the glance up (\e glance true on "displayOff"), "glanceTick" comes at each minute, for the shell to redraw the glance; the device is woken for it.
\param state State of the display. "Undefined", "dimmed", "off" or "on".
\param timeout Time in seconds after which the display turns off.
\param blockDisplay True if display \e state is blocked from changes.
\param active True if the timer that shuts down the display after \e timeout seconds of inactivity is running.
\param subscribed True if subscribed for updates.

\subsection com_palm_display_control_status_examples Examples:
\code
luna-send -n 1 -f luna://com.palm.display/control/status '{}'
\endcode

Example response for a succesful call:
\code
{
    "returnValue": true,
    "event": "request",
    "state": "off",
    "timeout": 120,
    "blockDisplay": "false",
    "active": false,
    "subscribed": false
}
\endcode
*/
bool DisplayManager::controlStatus(LSHandle *sh, LSMessage *message, void *ctx)
{
    SUBSCRIBE_SCHEMA_RETURN(sh, message);

    LSError lserror;
    LSErrorInit(&lserror);
    bool result = true;

    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;
    bool isPublic = ((DisplayCallbackCtx_t *)ctx)->isPublic;

    bool subscribed = false;
    const char *state = "undefined";

    result = LSSubscriptionProcess (sh, message, &subscribed, &lserror);
    if(!result)
    {
        LSErrorFree (&lserror);
        result = true;
        subscribed = false;
    }

    // "state" is what sleepd keys its suspend decision on ("off" lets the
    // device suspend, "on"/"dimmed" keep it awake):
    // - Off and OffSuspended are the only states where the display is off
    //   with nothing keeping the device up; OffSuspended is Off with the
    //   device already suspended, so it reports "off" too instead of
    //   "undefined".
    // - OffOnCall reports "on" on purpose: the panel is dark because the
    //   proximity sensor is covered during a call, but the device must
    //   stay awake for the call. allowSuspend() vetoes suspend in that
    //   state as well.
    // - DockMode and OnPuck are on (a docked device shows the dock UI).
    if (DisplayStateDim == dm->currentState())
        state = "dimmed";
    else if (DisplayStateOff == dm->currentState()
            || DisplayStateOffSuspended == dm->currentState())
        state = "off";
    else if (DisplayStateOn == dm->currentState()
            || DisplayStateOnLocked == dm->currentState()
            || DisplayStateOnPuck == dm->currentState()
            || DisplayStateDockMode == dm->currentState()
            || DisplayStateOffOnCall == dm->currentState())
        state = "on";
    else
        result = false;

    gchar *status = NULL;

    // We expose less information on the public bus than the private bus
    if (isPublic)
    {
        status = g_strdup_printf ("{\"returnValue\":true,\"event\":\"request\",\"state\":\"%s\",\"glance\":%s,\"subscribed\":%s}", state, dm->m_glanceShown ? "true" : "false", subscribed ? "true" : "false");
    }
    else
    {
        status = g_strdup_printf ("{\"returnValue\":true,\"event\":\"request\",\"state\":\"%s\",\"glance\":%s,\"timeout\":%i,\"blockDisplay\":\"%s\",\"active\":%s,\"subscribed\":%s}", state, dm->m_glanceShown ? "true" : "false", (dm->m_totalTimeout) / 1000, dm->m_dnast > 0 ? "true" : "false" , dm->m_activity->running() ? "true": "false", subscribed ? "true" : "false");
    }

    if (NULL != status)
        result = LSMessageReply(sh, message, status, &lserror);

    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (NULL != status)
        g_free(status);

    return true;
}

/*!
\page com_palm_display_control
\n
\section com_palm_display_control_glance_drawn glanceDrawn

\e Private.

com.palm.display/control/glanceDrawn

The shell says the glance is on the panel. With the display going off and the
glance coming up on a lit panel, the backlight is brought down to the glance's
level and the panel put in its low-power mode only then, or after 500 ms
without it. A call with \e subscribe true says the caller will confirm from
then on, for as long as the subscription lasts; without such a subscription
the panel does not wait.

The shell may draw the glance in two steps: its black first (\e face false),
and its face once the panel is in a doze mode (\e face true), so the face is
never shown at the display's level. Where the machine wants "dozeSuspend",
the panel holds "doze" until the face is drawn, or for 500 ms at most.

\subsection com_palm_display_control_glance_drawn_syntax Syntax:
\code
{
    "subscribe": boolean,
    "face": boolean
}
\endcode

\param subscribe true to say the caller confirms its glance draws; leave it out to confirm one.
\param face false: the glance's black is drawn, its face not yet; true or left out: the glance is drawn.

\subsection com_palm_display_control_glance_drawn_returns Returns:
\code
{
    "returnValue": boolean,
    "subscribed": boolean
}
\endcode
*/
bool DisplayManager::controlGlanceDrawn(LSHandle *sh, LSMessage *message, void *ctx)
{
    VALIDATE_SCHEMA_AND_RETURN(sh, message,
                               SCHEMA_2(OPTIONAL(subscribe, boolean), OPTIONAL(face, boolean)));

    LSError lserror;
    LSErrorInit(&lserror);

    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;

    // Without "face" the whole glance is drawn.
    bool face = true;
    const char *str = LSMessageGetPayload(message);
    json_object *root = str ? json_tokener_parse(str) : NULL;
    if (root) {
        json_object *label = json_object_object_get(root, "face");
        const bool bad = label && !json_object_is_type(label, json_type_boolean);
        if (label && !bad)
            face = json_object_get_boolean(label);
        json_object_put(root);
        if (bad) {
            if (!LSMessageReply(sh, message,
                                "{\"returnValue\":false,\"errorCode\":58,\"errorText\":\"'face' must be a boolean\"}",
                                &lserror)) {
                LSErrorPrint(&lserror, stderr);
                LSErrorFree(&lserror);
            }
            return true;
        }
    }

    bool subscribed = false;
    if (LSMessageIsSubscription(message))
    {
        if (!LSSubscriptionProcess(sh, message, &subscribed, &lserror))
        {
            LSErrorFree(&lserror);
            subscribed = false;
        }
        if (subscribed)
            dm->m_glanceDrawers++;
    }
    else if (!dm->m_displayOn)
    {
        if (!dm->m_glanceDrawn)
        {
            dm->m_glanceDrawn = true;
            if (face)
                dm->m_glanceFaceDrawn = true;
            // backlightOff() is still waiting for the frame: carry on.
            if (dm->m_glanceDrawTimer->running())
                dm->backlightOff();
            // Or the panel is already holding "doze" for the face (the glance
            // came up on a dark panel, where nothing waits for the first frame).
            else if (face)
                dm->glanceFaceDrawn();
        }
        else if (face && !dm->m_glanceFaceDrawn)
        {
            dm->glanceFaceDrawn();
        }
    }

    gchar *reply = g_strdup_printf("{\"returnValue\":true,\"subscribed\":%s}",
                                   subscribed ? "true" : "false");
    if (!LSMessageReply(sh, message, reply, &lserror))
    {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }
    g_free(reply);
    return true;
}

bool DisplayManager::controlLockStatus(LSHandle *sh, LSMessage *message, void *ctx)
{
    SUBSCRIBE_SCHEMA_RETURN(sh, message);

    LSError lserror;
    LSErrorInit(&lserror);
    bool result = true;

    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;

    bool subscribed = false;
    const char *state = "undefined";

    result = LSSubscriptionProcess (sh, message, &subscribed, &lserror);
    if(!result)
    {
        LSErrorFree (&lserror);
        result = true;
        subscribed = false;
    }

    switch (dm->m_lockState) {
    case DisplayLockDockMode:
        state = "dockmode";
        break;
    case DisplayLockLocked:
        state = "locked";
        break;
    case DisplayLockUnlocked:
        state = "unlocked";
        break;
    default:
        break;
    }

    gchar *payload = g_strdup_printf("{\"returnValue\":true,\"subscribed\":%s,\"lockState\":\"%s\"}",
                                     subscribed ? "true" : "false", state);

    if (NULL != payload)
        result = LSMessageReply(sh, message, payload, &lserror);

    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (NULL != payload)
        g_free(payload);

    return true;
}

/*! \page com_palm_display_control
 * \n
 * \section com_palm_display_control_notify_user_activity notifyUserActivity
 *
 * The user is doing something the display manager cannot see for itself, and the
 * screen should not dim or blank as though the device were idle.
 *
 * It exists for typing. Only touch and the power key reach this process as input
 * - the former from nyx, the latter from nyx's fixed set of custom keys, which
 * has no room for ordinary keyboard keys - so on a device with a physical
 * keyboard the screen dimmed and blanked mid-sentence with nothing to say
 * otherwise. Whoever does see those keys reports them here.
 *
 * Takes no arguments, and is cheap enough to call on a key: it sets the last
 * event time, undims, and restarts the inactivity timer. It will not wake a
 * display that is off, on purpose - a keyboard pressed against the inside of a
 * pocket would otherwise hold the device awake indefinitely.
 *
 * \code
 * luna-send -n 1 luna://com.palm.display/control/notifyUserActivity '{}'
 * \endcode
 */
bool DisplayManager::controlNotifyUserActivity(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;

    dm->handleUserActivity();

    if (!LSMessageReply(sh, message, "{\"returnValue\":true}", &lserror)) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }

    return true;
}

bool DisplayManager::controlAlert(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"status": string}
    VALIDATE_SCHEMA_AND_RETURN(sh, message, SCHEMA_1(REQUIRED(status, string)));

    bool result = false;
    const char* str = LSMessageGetPayload(message);
    json_object* root = 0;
    json_object* label = 0;
    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;
    const char *errorText = NULL;
    int errorCode = 0;

    if (!str)
         goto done;

    root = json_tokener_parse(str);
    if (!root)
         goto done;

    label = json_object_object_get(root, "status");
    if (json_object_get_boolean(label))
    {
        const char *status = json_object_get_string(json_object_object_get(root, "status"));
        int state = 0;

        if (g_strcmp0(status, "generic-activated") == 0)
            state = DISPLAY_ALERT_GENERIC_ACTIVATED;
        else if (g_strcmp0(status, "phonecall-activated") == 0)
            state = DISPLAY_ALERT_PHONECALL_ACTIVATED;
        else if (g_strcmp0(status, "generic-deactivated") == 0)
            state = DISPLAY_ALERT_GENERIC_DEACTIVATED;
        else if (g_strcmp0(status, "phonecall-deactivated") == 0)
            state = DISPLAY_ALERT_PHONECALL_DEACTIVATED;
        else if (g_strcmp0(status, "banner-activated") == 0)
            state = DISPLAY_BANNER_ACTIVATED;
        else if (g_strcmp0(status, "banner-deactivated") == 0)
            state = DISPLAY_BANNER_DEACTIVATED;
        else if (g_strcmp0(status, "cancel") == 0)
            state = DISPLAY_ALERT_CANCEL;
        else {
            errorText = "Unknown status";
            errorCode = 1;
            goto done;
        }

        result = dm->alert(state);
    }

done:
    if (result)
        result = LSMessageReply(sh, message, "{\"returnValue\":true}", &lserror);
    else
    {
        gchar *r = g_strdup_printf ("{\"returnValue\":false,\"errorCode\":%i,\"errorText\":\"%s\"}", errorCode, errorText);
        result = LSMessageReply(sh, message, r, &lserror);
        g_free (r);
    }

    if(!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (root)
        json_object_put(root);

    return true;
}

/*
 * com.palm.display/control/setLockStatus {"status": "lock" | "unlock", "token": string}
 *
 * "lock" needs nothing. "unlock" while a passcode is set needs the
 * unlockToken luna-authmanager gave this caller for the right passcode (or
 * for a finger or face it allowed); it is spent there before the display
 * unlocks, and the reply waits for that. Without one the screen stays
 * locked: the lock is no longer the lock screen's word alone.
 */
bool DisplayManager::controlSetLockStatus(LSHandle *sh, LSMessage *message, void *ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // {"status": string, "token": string}; token only for "unlock"
    VALIDATE_SCHEMA_AND_RETURN(sh, message, SCHEMA_2(REQUIRED(status, string), OPTIONAL(token, string)));

    bool result = false;
    const char* str = LSMessageGetPayload(message);
    json_object* root = 0;
    json_object* label = 0;
    DisplayManager *dm = ((DisplayCallbackCtx_t *)ctx)->ctx;
    const char *errorText = NULL;
    int errorCode = 0;

    if (!str)
         goto done;

    root = json_tokener_parse(str);
    if (!root)
         goto done;

    label = json_object_object_get(root, "status");
    if (json_object_get_boolean(label))
    {
        const char *status = json_object_get_string(json_object_object_get(root, "status"));

        if (g_strcmp0(status, "lock") == 0) {
            dm->lock();
            result = true;
        }
        else if (g_strcmp0(status, "unlock") == 0) {
            if (!dm->unlockRequiresToken()) {
                dm->unlock();
                result = true;
            }
            else if (dm->requestTokenUnlock(sh, message, root, false, errorText)) {
                // Answered once luna-authmanager has spent the token.
                json_object_put(root);
                return true;
            }
            else {
                g_warning("%s: unlock refused: %s", __PRETTY_FUNCTION__, errorText);
                errorCode = 2;
            }
        }
        else {
            errorText = "Unknown status";
            errorCode = 1;
        }
    }

done:
    if (result)
        result = LSMessageReply(sh, message, "{\"returnValue\":true}", &lserror);
    else
    {
        gchar *r = g_strdup_printf ("{\"returnValue\":false,\"errorCode\":%i,\"errorText\":\"%s\"}", errorCode, errorText);
        result = LSMessageReply(sh, message, r, &lserror);
        g_free (r);
    }

    if(!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    if (root)
        json_object_put(root);

    return true;
}

DisplayManager::~DisplayManager()
{
    // Unlocks still waiting on luna-authmanager are dropped unanswered.
    for (PendingUnlock* p : m_pendingUnlocks) {
        LSError lserror;
        LSErrorInit(&lserror);
        if (p->call != LSMESSAGE_TOKEN_INVALID && !LSCallCancel(p->sh, p->call, &lserror))
            LSErrorFree(&lserror);
        LSMessageUnref(p->message);
        delete p;
    }
    m_pendingUnlocks.clear();

    // Stop timers first
    if (m_activity) {
        m_activity->stop();
        delete m_activity;
        m_activity = NULL;
    }
    if (m_power) {
        m_power->stop();
        delete m_power;
        m_power = NULL;
    }
    if (m_slider) {
        m_slider->stop();
        delete m_slider;
        m_slider = NULL;
    }
    if (m_alertTimer) {
        m_alertTimer->stop();
        delete m_alertTimer;
        m_alertTimer = NULL;
    }
    if (m_watchdog) {
        m_watchdog->stop();
        delete m_watchdog;
        m_watchdog = NULL;
    }
    if (m_bannerWakeTimer) {
        m_bannerWakeTimer->stop();
        delete m_bannerWakeTimer;
        m_bannerWakeTimer = NULL;
    }
    if (m_wakeProximityTimer) {
        m_wakeProximityTimer->stop();
        delete m_wakeProximityTimer;
        m_wakeProximityTimer = NULL;
    }
    if (m_glanceAlarmSource) {
        g_source_remove(m_glanceAlarmSource);
        m_glanceAlarmSource = 0;
    }
    if (m_glanceTickAwake) {
        g_source_remove(m_glanceTickAwake);
        m_glanceTickAwake = 0;
    }
    if (m_glanceTickSource) {
        g_source_remove(m_glanceTickSource);
        m_glanceTickSource = 0;
    }
    if (m_glanceTickFd >= 0) {
        close(m_glanceTickFd);
        m_glanceTickFd = -1;
    }
    if (m_glanceAlarmFd >= 0) {
        close(m_glanceAlarmFd);
        m_glanceAlarmFd = -1;
    }
    if (m_compositorTimer) {
        m_compositorTimer->stop();
        delete m_compositorTimer;
        m_compositorTimer = NULL;
    }
    if (m_glanceDrawTimer) {
        m_glanceDrawTimer->stop();
        delete m_glanceDrawTimer;
        m_glanceDrawTimer = NULL;
    }
    if (m_glanceFaceTimer) {
        m_glanceFaceTimer->stop();
        delete m_glanceFaceTimer;
        m_glanceFaceTimer = NULL;
    }

    // Clean up AmbientLightSensor
    delete m_als;
    m_als = NULL;

    // Clean up display states
    clearStates();
    delete[] m_displayStates;
    m_displayStates = NULL;

    // Unregister Luna service
    LSError lserror;
    LSErrorInit(&lserror);
    if (!LSUnregister(m_service, &lserror)) {
        g_message("%s: failed at %s with message %s", __FUNCTION__, lserror.func, lserror.message);
        LSErrorFree(&lserror);
    }

    m_instance = NULL;
}

void DisplayManager::slotEmergencyMode (bool enable)
{
    if (enable)
        updateState (DISPLAY_EVENT_ENTER_EMERGENCY_MODE);
    else
        updateState (DISPLAY_EVENT_EXIT_EMERGENCY_MODE);
}

void DisplayManager::slotAlsEnabled (bool enable)
{
    g_message ("%s: ALS being %s", __PRETTY_FUNCTION__, enable ? "enabled" : "disabled");
    if (enable) {
        if (currentState() == DisplayStateOn
                || currentState() == DisplayStateOnLocked
                || currentState() == DisplayStateOnPuck
                || currentState() == DisplayStateDockMode)
            m_als->start();
    }
    else {
        m_als->stop();
        updateBrightness();
    }
}

void DisplayManager::markBootFinished(bool finished)
{
    if (finished) {
        // If boot was already finished before we have to deal with a restart of the
        // whole UI hére and therefore turning on the display
        if (m_bootFinished) {
            on();
        }
        else {
            m_bootFinished = true;
            // Every state timeout bails out (single-shot, no re-arm) while
            // boot is not finished, so whatever timer expired during boot
            // is gone by now. Re-arm the active state's timer so the
            // display cannot stay on forever after a slow boot.
            g_message ("%s: boot finished, re-arming inactivity timer", __PRETTY_FUNCTION__);
            m_currentState->startInactivityTimer();
        }
        // Update compass with correct lat/long
        requestCurrentLocation();
    }
}

void DisplayManager::slotPostMaximumBrightness(int brightness)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = true;

    gchar *payload = g_strdup_printf(
            "{\"returnValue\":true,\"subscribed\":true,\"maximumBrightness\":%i}",
            brightness);

    if (NULL != payload)
        result = LSSubscriptionReply(m_service, "/control/getProperty", payload,
                &lserror);
    if (!result) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }
    g_free(payload);
}

void DisplayManager::slotShowIME()
{
    setTouchpanelMode(true);
}

void DisplayManager::slotHideIME()
{
    if (!m_activeTouchpanel)
        setTouchpanelMode(false);
}

void DisplayManager::slotBluetoothKeyboardActive(bool active)
{
    // when the bluetooth keyboard connects to the device,
    // also attempt to unlock the device
    if (active)
        unlock();
}

bool DisplayManager::updateState (int eventType)
{
    switch (eventType)
    {
        case DISPLAY_EVENT_SLIDER_UNLOCKED:
            {
                m_sliderOpen = true;
                m_currentState->handleEvent (DisplayEventSliderOpen);
            }
            break;
        case DISPLAY_EVENT_SLIDER_LOCKED:
            {
                m_sliderOpen = false;
                m_currentState->handleEvent (DisplayEventSliderClose);
                updateBrightness();
            }
            break;
        case DISPLAY_EVENT_POWER_BUTTON_UP:
            {
                if (m_power->running())
                    m_power->stop ();

                // Disabling this for now in Dartfish, as we for now are using Emergency Mode for the Full Screen FLASH player
//                if (SystemUiController::instance()->isInEmergencyMode ()) {
//                    g_warning ("%s: in emergency mode, ignoring power button up", __PRETTY_FUNCTION__);
//                    break;
//                }

                if (m_blockedPowerKey > 0)
                {
                    // special mode. Do not do anything. Let the subscirbers know bout powerbutton but drop it.
                    g_warning ("%s: block power key is set, forwarding this to subscribers but ignoring it internally.", __PRETTY_FUNCTION__);
                    LSError lserror;
                    LSErrorInit(&lserror);
                    bool result = LSSubscriptionReply (m_service, POWER_KEY_BLOCK_SUBSCRIPTION_KEY, "{\"powerKey\":\"released\"}", &lserror);
                    if (!result)
                    {
                        g_message ("%s: failed at %s with message %s", __FUNCTION__, lserror.func, lserror.message);
                        LSErrorFree(&lserror);
                    }
                }
                else
                {
                   if (m_glanceShown && !m_displayOn
                           && (currentState() == DisplayStateOff || currentState() == DisplayStateOffSuspended))
                    {
                        // The power key with the glance up powers the panel
                        // down; the next press lights the display.
                        m_glanceDismissed = true;
                        refreshGlance ("power key");
                    }
                   else if (!(m_onCall && currentState() == DisplayStateOnPuck))
                    {
                        g_message ("%s: power key press", __PRETTY_FUNCTION__);
                        userTookDisplay();
                        m_currentState->handleEvent (DisplayEventPowerKeyPress);
                    }
                }
            }
            break;
        case DISPLAY_EVENT_POWER_BUTTON_DOWN:
            {
                m_dropPowerKey = false;
                // start the timer
        if ((currentState() == DisplayStateOn
                    || currentState() == DisplayStateOnPuck
                    || currentState() == DisplayStateDockMode
                    || currentState() == DisplayStateDim)
                && !m_power->running()) {
                    m_power->start (m_powerKeyTimeout);
        }
            }
            break;
        case DISPLAY_EVENT_INDUCTIVE_CHARGER_DISCONNECTED:
            {
                g_message ("%s: off the puck", __PRETTY_FUNCTION__);
                m_currentState->handleEvent (DisplayEventOffPuck);
        Q_EMIT signalPuckConnected (false);
            }
            break;
        case DISPLAY_EVENT_INDUCTIVE_CHARGER_CONNECTED:
            {
                g_message ("%s: on the puck", __PRETTY_FUNCTION__);
        Q_EMIT signalPuckConnected (true);
                m_currentState->handleEvent (DisplayEventOnPuck);
            }
            break;
        case DISPLAY_EVENT_USB_CHARGER_DISCONNECTED:
            {
                m_currentState->handleEvent (DisplayEventUsbOut);
            }
            break;
        case DISPLAY_EVENT_USB_CHARGER_CONNECTED:
            {
                m_currentState->handleEvent (DisplayEventUsbIn);
            }
            break;
        case DISPLAY_EVENT_ALS_REGION_CHANGED:
            {
                m_currentState->handleEvent (DisplayEventAlsChange);
            }
            break;
        case DISPLAY_EVENT_ENTER_EMERGENCY_MODE:
            {
        /*
        if (SystemUiController::instance()->isInEmergencyMode()) {
            g_message ("%s: entering emergency mode, pushing DNAST\n", __PRETTY_FUNCTION__);
            gchar *report = g_strdup_printf ("%s-dm-in-emergency-mode", __FUNCTION__);
            pushDNAST (report);
            g_free (report);
        }
        */
            }
            break;
        case DISPLAY_EVENT_EXIT_EMERGENCY_MODE:
            {
        /*
        if (!SystemUiController::instance()->isInEmergencyMode()) {
            g_message ("%s: exiting emergency mode, popping DNAST\n", __PRETTY_FUNCTION__);
            gchar *report = g_strdup_printf ("%s-dm-in-emergency-mode", __FUNCTION__);
            popDNAST (report);
            g_free (report);
        }
        */
            }
            break;
        case DISPLAY_EVENT_PROXIMITY_ON:
            {
                m_currentState->handleEvent (DisplayEventProximityOn);
            }
            break;
        case DISPLAY_EVENT_PROXIMITY_OFF:
            {
                m_currentState->handleEvent (DisplayEventProximityOff);
            }
            break;
        case DISPLAY_EVENT_ON_CALL:
            {
                m_currentState->handleEvent (DisplayEventOnCall);
            }
            break;
        case DISPLAY_EVENT_OFF_CALL:
            {
                m_currentState->handleEvent (DisplayEventOffCall);
            }
            break;
        case DISPLAY_EVENT_HOME_BUTTON_UP:
            {
                if(HostBase::instance()->homeButtonWakesUpScreen())
                {
                    m_lastEvent = Time::curTimeMs();
                }
                m_currentState->handleEvent (DisplayEventHomeKeyPress);
            }
            break;
        default:
            g_warning("%s: unhandled eventType (%i)", __PRETTY_FUNCTION__, eventType);
    }

    return true;
}

bool DisplayManager::activity()
{
    uint32_t now = Time::curTimeMs();
    g_debug("%s: now=%i last=%i diff=%i", __PRETTY_FUNCTION__, now, m_lastEvent, now - m_lastEvent);

    if (now <  m_activityTimeout + m_lastEvent)
    {
        g_debug("%s: restart the timer in %i", __PRETTY_FUNCTION__, m_activityTimeout + m_lastEvent - now);
        m_activity->start (m_activityTimeout + m_lastEvent - now);
    }
    else
    {
        notifySubscribers (DISPLAY_EVENT_INACTIVE);
    }

    return false;
}

// Re-arm the current state's inactivity timer after one of its inputs
// (charger, call/proximity, DNAST, boot state) changed. States that have
// no inactivity timer (Off, OffOnCall, DockMode, OffSuspended) only
// refresh m_lastEvent, so this is safe to call from any state.
void DisplayManager::rearmInactivityTimer()
{
    g_debug ("%s: state %d", __PRETTY_FUNCTION__, currentState());
    m_currentState->startInactivityTimer();
}

int DisplayManager::watchdogPeriod() const
{
    // Half the off timeout so a lost timer costs at most one extra half
    // period, but never busier than every 5 s.
    return std::max (m_offTimeout / 2, WATCHDOG_MIN_PERIOD_MS);
}

// Inactivity watchdog.
//
// All state timers are single-shot: the timeout handlers return false and
// only re-arm the timer themselves while there is idle time left. A number
// of paths let the expiry slip through without a re-arm (timeout while
// boot was not finished, DNAST push/pop races, a call or charger flag that
// changed under a running timer, a preference change, ...). Once that
// happens nothing ever brings the display to Dim/Off again and sleepd
// never sees "off".
//
// Instead of chasing every such path, this periodic timer (period
// watchdogPeriod(), i.e. max(offTimeout/2, 5 s)) asks the current state to
// check its own timer. A state that has an inactivity timer and finds it
// NOT running while it should be calls its own timeout handler, which
// compares now against m_lastEvent + the state's timeout: either it
// re-arms the timer for the remaining idle time or it performs the
// overdue transition (On -> Dim, Dim/OnLocked -> Off, OnPuck -> DockMode)
// right away. States without a timer, DNAST, and "boot not finished" are
// no-ops here, exactly as they are for the real timers.
bool DisplayManager::inactivityWatchdog()
{
    if (m_bootFinished && !isDNAST())
        m_currentState->checkInactivityTimer();

    return true; // periodic
}

bool DisplayManager::slider()
{
    if (m_slidingNow)
    {
        g_warning("%s: optical sensor timeout", __FUNCTION__);
        m_slidingNow = NOT_SLIDING;
    }

    return false;
}

void DisplayManager::backlightOn (int displayBrightness, int keyBrightness)
{
    g_debug("%s: displayBrightness %d keyBrightness %d", __PRETTY_FUNCTION__,
            displayBrightness, keyBrightness);

    // Ignore als for now (led-controller module needs t
    LedControl* lcKeypadAndDisplay = HostBase::instance()->getLedControlKeypadAndDisplay();
    if (NULL == lcKeypadAndDisplay) {
        g_message("%s: LedControlKeypad returns NULL", __PRETTY_FUNCTION__);
        // no backlight controller (an emulator or VM): the panel is lit as
        // soon as the compositor has it on. Say so, as backlightOff() does
        // for off; otherwise m_backlightIsOn stays false and every power key
        // press is dropped as "backlight not on yet".
        backlightOnCallback(this);
        return;
    }

    lcKeypadAndDisplay->setBrightness(keyBrightness,
        displayBrightness, &DisplayManager::backlightOnCallback, this);
}

void DisplayManager::backlightOnCallback(void *ctx)
{
    DisplayManager *dm = (DisplayManager *)ctx;

    dm->m_backlightIsOn = true;
    g_message("%s: setting m_backlightIsOn to true", __PRETTY_FUNCTION__);

    if (!dm->m_touchpanelIsOn)
    {
        if (dm->m_displayOn)
            dm->touchPanelOn();
        else
            g_warning("%s: display is supposed to be off, not turning on touchpanel", __PRETTY_FUNCTION__);

        if (dm->m_displayOn)
                dm->touchPanelOn();
        else
                g_warning("%s: display is supposed to be off, not turning on touchpanel", __PRETTY_FUNCTION__);
    }

    // turn vsync on as soon as the display is on to avoid tearing
    changeVsyncControl(true);
}

void DisplayManager::setActiveTouchpanel (bool enable)
{
    m_activeTouchpanel = enable;
    setTouchpanelMode (enable);
}

void DisplayManager::setTouchpanelMode (bool active)
{
#if defined(HAS_NYX)
    LSError lserror;
    LSErrorInit (&lserror);
    nyx_error_t err;

    InputControl* ic = HostBase::instance()->getInputControlTouchpanel();
    if (NULL != ic)
    {
        // The mode is a mask and the wake gesture is a bit of it: setting the
        // keyboard mode alone would disarm the gesture.
        g_message ("%s: Setting nyx touchpanel mode to %d", __PRETTY_FUNCTION__, touchpanelModeMask(active));
        err = nyx_touchpanel_set_mode (ic->getHandle(), touchpanelModeMask(active));
       if (err) {
           g_warning("%s: failed to set Touchpanel mode !", __PRETTY_FUNCTION__);
       }
    }
#else
    Q_UNUSED(active);
#endif
}

int32_t DisplayManager::touchpanelModeMask(bool keyboard) const
{
    int32_t mask = keyboard ? NYX_TOUCHPANEL_MODE_VIRTUAL_KEYBOARD
                            : NYX_TOUCHPANEL_MODE_DEFAULT;
    if (m_wakeGestureArmed)
        mask |= NYX_TOUCHPANEL_MODE_WAKE_GESTURE;
    return mask;
}

/*
 * Double tap to wake.
 *
 * The touch controller detects the double tap itself, in the low-power mode
 * it stays in while the display is off, and its kernel driver reports it as a
 * key. nyx's touchpanel module knows the driver's switch for it and which key
 * that is (nyx.conf, [module.touchpanel] wake_gesture_*), arms it when the
 * mode mask has NYX_TOUCHPANEL_MODE_WAKE_GESTURE and hands the gesture on as
 * a touch event whose gestureKey is KEY_WAKEUP; InputEventMonitor brings that
 * to handleWakeGesture().
 *
 * A module whose device has no such switch answers NYX_ERROR_NOT_IMPLEMENTED,
 * and that is all "supported" means here.
 *
 * The switch is only written while the display is on. Drivers read it once
 * when the panel goes to sleep and again when it wakes, and take it for
 * unchanged in between: ft5435_ts (Xiaomi Mi A1) pairs enable_irq with
 * disable_irq that way, and a switch flipped while the panel sleeps leaves
 * its interrupt disabled until a reboot, touch and all. So a setting changed
 * with the display off, or found at start, is written when the display next
 * goes off, just before the panel is put to sleep; a driver that boots armed
 * reports until then, and handleWakeGesture ignores it.
 */
void DisplayManager::armWakeGesture ()
{
    bool supported = false;

#if defined(HAS_NYX)
    InputControl* ic = HostBase::instance()->getInputControlTouchpanel();
    if (NULL != ic && NULL != ic->getHandle())
    {
        int32_t mode = 0;
        supported = (NYX_ERROR_NONE == nyx_touchpanel_get_mode (ic->getHandle(), &mode));

        if (supported && m_displayOn)
        {
            const bool wasArmed = m_wakeGestureArmed;
            m_wakeGestureArmed = m_tapToWake;
            nyx_error_t err = nyx_touchpanel_set_mode (ic->getHandle(), touchpanelModeMask(m_activeTouchpanel));
            if (NYX_ERROR_NONE != err)
            {
                m_wakeGestureArmed = wasArmed;
                g_warning ("%s: the touch panel did not take the wake gesture setting (nyx error %d)",
                           __PRETTY_FUNCTION__, (int) err);
            }
        }
    }
#endif

    if (supported != m_tapToWakeSupported)
        g_message ("%s: the touch panel's wake gesture is %s", __PRETTY_FUNCTION__,
                   supported ? "available" : "not available");

    m_tapToWakeSupported = supported;
}

bool DisplayManager::setTapToWake (bool enable, bool save)
{
    bool result = true;
    const bool changed = (enable != m_tapToWake);

    m_tapToWake = enable;
    armWakeGesture ();

    if (!enable && !(glanceWatchesProximity () && !m_displayOn))
        watchWakeProximity (false);

    if (changed)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        gchar *payload = g_strdup_printf ("{\"returnValue\":true,\"subscribed\":true,\"tapToWake\":%s}",
                                          m_tapToWake ? "true" : "false");
        if (!LSSubscriptionReply (m_service, "/control/getProperty", payload, &lserror))
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
        g_free (payload);
    }

    if (save)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        gchar *payload = g_strdup_printf ("{\"appId\":\"com.palm.display\",\"key\":\"tapToWake\",\"value\":{\"tapToWake\":%s}}",
                                          m_tapToWake ? "true" : "false");
        result = LSCallOneReply (m_service, URI_PREFS_SET, payload, NULL, NULL, NULL, &lserror);
        g_free (payload);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return result;
}

/*
 * Glance.
 *
 * The machine says whether its panel has a low-power mode, in [Display] of
 * luna.conf or (taking precedence, as a machine's file) luna-platform.conf:
 *
 *   LowPowerDisplay=true    the panel can stay lit in a low-power mode
 *   GlanceBrightness=10     backlight level while it does (1-100)
 *   GlanceDozeSuspend=true  the panel holds its frame between the shell's
 *                           redraws ("dozeSuspend"); only for a panel that
 *                           stays lit going back to "doze" for a frame
 *
 * It is not asked of the compositor: a hwcomposer accepts doze on panels that
 * have no such mode and keeps them plainly on (a video mode panel on the
 * Galaxy A3), which would cost the battery a lit panel all night. A compositor
 * that refuses the mode, though, takes it away (glanceRefused).
 */
void DisplayManager::readGlanceConfig ()
{
    static const char *const files[] = { "/etc/palm/luna.conf", "/etc/palm/luna-platform.conf" };

    for (const char *file : files)
    {
        GKeyFile *keyFile = g_key_file_new ();
        if (g_key_file_load_from_file (keyFile, file, G_KEY_FILE_NONE, NULL))
        {
            GError *error = NULL;
            gboolean lowPower = g_key_file_get_boolean (keyFile, "Display", "LowPowerDisplay", &error);
            if (error)
                g_clear_error (&error);
            else
                m_glanceSupported = lowPower;

            gint brightness = g_key_file_get_integer (keyFile, "Display", "GlanceBrightness", &error);
            if (error)
                g_clear_error (&error);
            else
                m_glanceBrightness = CLAMP (brightness, 1, 100);

            gboolean dozeSuspend = g_key_file_get_boolean (keyFile, "Display", "GlanceDozeSuspend", &error);
            if (error)
                g_clear_error (&error);
            else
                m_glanceDozeSuspend = dozeSuspend;

            gint minBattery = g_key_file_get_integer (keyFile, "Display", "GlanceMinBattery", &error);
            if (error)
                g_clear_error (&error);
            else
                m_glanceMinBattery = CLAMP (minBattery, 0, 100);
        }
        g_key_file_free (keyFile);
    }

    g_message ("%s: glance %s (brightness %d, not under %d%% battery, %s)", __PRETTY_FUNCTION__,
               m_glanceSupported ? "available" : "not available", m_glanceBrightness, m_glanceMinBattery,
               m_glanceDozeSuspend ? "dozeSuspend" : "doze");
}

// Whether a display that is off shows the glance: the setting is on, the
// panel has the mode, and it is a plain display off. A display that goes off
// during a call is in OffOnCall, held off against the ear or not: no glance.
// And none of what takes it down (see m_glanceTimedOut in the header) holds.
bool DisplayManager::glanceWanted ()
{
    if (!m_glance || !m_glanceSupported || m_displayOn || !m_currentState)
        return false;

    if (m_glanceTimedOut || m_glanceDismissed)
        return false;

    // The sensor tap to wake runs, started as the display went off: covered
    // since then is a pocket or a face-down phone.
    if (m_wakeProximityWatching && m_wakeProximityCovered)
        return false;

    if (m_glanceMinBattery > 0 && m_batteryL < m_glanceMinBattery && m_chargerConnected == CHARGER_NONE)
        return false;

    const DisplayState state = currentState ();
    return state == DisplayStateOff || state == DisplayStateOffSuspended;
}

// The glance needs the proximity sensor while the display is off, as an
// armed wake gesture does.
bool DisplayManager::glanceWatchesProximity () const
{
    return m_glance && m_glanceSupported;
}

// Something glanceWanted() goes by has changed: with the display off, the
// glance comes up or goes to match it.
void DisplayManager::refreshGlance (const char *why)
{
    if (m_displayOn || !m_currentState)
        return;

    const DisplayState state = currentState ();
    if (state != DisplayStateOff && state != DisplayStateOffSuspended)
        return;

    if (glanceWanted () == m_glanceShown)
        return;

    g_message ("%s: %s, glance %s", __PRETTY_FUNCTION__, why, m_glanceShown ? "down" : "up");
    notifySubscribers (DISPLAY_EVENT_OFF);
    backlightOff ();
}

bool DisplayManager::glanceTimeoutFired ()
{
    m_glanceAlarmArmed = false;
    m_glanceTimedOut = true;
    refreshGlance ("glance timeout");
    return false;
}

void DisplayManager::armGlanceAlarm (int seconds)
{
    if (m_glanceAlarmFd < 0)
    {
        m_glanceAlarmFd = timerfd_create (CLOCK_BOOTTIME_ALARM, TFD_NONBLOCK | TFD_CLOEXEC);
        if (m_glanceAlarmFd < 0)
        {
            g_warning ("%s: no wake alarm (%s): the glance timeout is seen at the next wake",
                       __PRETTY_FUNCTION__, g_strerror (errno));
            m_glanceAlarmFd = timerfd_create (CLOCK_BOOTTIME, TFD_NONBLOCK | TFD_CLOEXEC);
        }
        if (m_glanceAlarmFd < 0)
        {
            g_warning ("%s: no timer for the glance timeout (%s)", __PRETTY_FUNCTION__, g_strerror (errno));
            return;
        }
        m_glanceAlarmSource = g_unix_fd_add (m_glanceAlarmFd, G_IO_IN, &DisplayManager::glanceAlarmReady, this);
    }

    struct itimerspec spec = {};
    spec.it_value.tv_sec = seconds;
    if (timerfd_settime (m_glanceAlarmFd, 0, &spec, NULL) < 0)
    {
        g_warning ("%s: could not set the glance timeout (%s)", __PRETTY_FUNCTION__, g_strerror (errno));
        return;
    }
    m_glanceAlarmArmed = true;
}

void DisplayManager::disarmGlanceAlarm ()
{
    if (!m_glanceAlarmArmed)
        return;
    m_glanceAlarmArmed = false;

    struct itimerspec spec = {};
    if (m_glanceAlarmFd >= 0 && timerfd_settime (m_glanceAlarmFd, 0, &spec, NULL) < 0)
        g_warning ("%s: could not clear the glance timeout (%s)", __PRETTY_FUNCTION__, g_strerror (errno));
}

gboolean DisplayManager::glanceAlarmReady (gint fd, GIOCondition condition, gpointer ctx)
{
    DisplayManager *dm = static_cast<DisplayManager *> (ctx);

    uint64_t expirations = 0;
    if (read (fd, &expirations, sizeof (expirations)) != (ssize_t) sizeof (expirations))
        return G_SOURCE_CONTINUE;   // disarmed since it became readable

    if (dm->m_glanceAlarmArmed)
        dm->glanceTimeoutFired ();
    return G_SOURCE_CONTINUE;
}

// The glance comes up or goes; its clock ticks while it is up.
void DisplayManager::setGlanceShown (bool shown)
{
    m_glanceShown = shown;
    if (shown)
        armGlanceTick ();
    else
        disarmGlanceTick ();
}

// Sets the tick for the start of the next minute, in absolute time, so it
// falls on the minute however long the device slept. A change of the clock
// cancels it (TFD_TIMER_CANCEL_ON_SET): glanceTickReady then ticks at once
// and sets the next one by the new clock.
void DisplayManager::armGlanceTick ()
{
    if (m_glanceTickFd < 0)
    {
        m_glanceTickFd = timerfd_create (CLOCK_REALTIME_ALARM, TFD_NONBLOCK | TFD_CLOEXEC);
        if (m_glanceTickFd < 0)
        {
            g_warning ("%s: no wake alarm (%s): the glance clock is only right while awake",
                       __PRETTY_FUNCTION__, g_strerror (errno));
            m_glanceTickFd = timerfd_create (CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
        }
        if (m_glanceTickFd < 0)
        {
            g_warning ("%s: no timer for the glance clock (%s)", __PRETTY_FUNCTION__, g_strerror (errno));
            return;
        }
        m_glanceTickSource = g_unix_fd_add (m_glanceTickFd, G_IO_IN, &DisplayManager::glanceTickReady, this);
    }

    struct timespec now = {};
    clock_gettime (CLOCK_REALTIME, &now);
    struct itimerspec spec = {};
    spec.it_value.tv_sec = (now.tv_sec / 60 + 1) * 60;
    if (timerfd_settime (m_glanceTickFd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &spec, NULL) < 0)
    {
        g_warning ("%s: could not set the glance clock (%s)", __PRETTY_FUNCTION__, g_strerror (errno));
        return;
    }
    m_glanceTickArmed = true;
}

void DisplayManager::disarmGlanceTick ()
{
    if (m_glanceTickAwake)
    {
        g_source_remove (m_glanceTickAwake);
        m_glanceTickAwake = 0;
    }
    if (!m_glanceTickArmed)
        return;
    m_glanceTickArmed = false;

    struct itimerspec spec = {};
    if (m_glanceTickFd >= 0 && timerfd_settime (m_glanceTickFd, 0, &spec, NULL) < 0)
        g_warning ("%s: could not clear the glance clock (%s)", __PRETTY_FUNCTION__, g_strerror (errno));
}

void DisplayManager::glanceTicked ()
{
    m_glanceTickArmed = false;
    if (!m_glanceShown)
        return;

    notifySubscribers (DISPLAY_EVENT_GLANCE_TICK);

    if (m_glanceTickAwake)
        g_source_remove (m_glanceTickAwake);
    m_glanceTickAwake = g_timeout_add (GLANCE_TICK_AWAKE_MS, &DisplayManager::glanceTickAwakeOver, this);

    armGlanceTick ();
}

gboolean DisplayManager::glanceTickReady (gint fd, GIOCondition condition, gpointer ctx)
{
    DisplayManager *dm = static_cast<DisplayManager *> (ctx);

    // ECANCELED: the clock was changed. That is a tick too, by the new clock.
    uint64_t expirations = 0;
    const ssize_t got = read (fd, &expirations, sizeof (expirations));
    if (got != (ssize_t) sizeof (expirations) && !(got < 0 && errno == ECANCELED))
        return G_SOURCE_CONTINUE;   // disarmed since it became readable

    if (dm->m_glanceTickArmed)
        dm->glanceTicked ();
    return G_SOURCE_CONTINUE;
}

gboolean DisplayManager::glanceTickAwakeOver (gpointer ctx)
{
    DisplayManager *dm = static_cast<DisplayManager *> (ctx);
    dm->m_glanceTickAwake = 0;
    return G_SOURCE_REMOVE;
}

// The compositor has no low-power panel mode: the glance is not available
// here after all, and a display that was going to show it goes dark.
void DisplayManager::glanceRefused ()
{
    g_warning ("%s: the compositor has no low-power panel mode, glance is not available", __PRETTY_FUNCTION__);

    const bool wasSupported = m_glanceSupported;
    m_glanceSupported = false;
    setGlanceShown(false);

    if (wasSupported)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        if (!LSSubscriptionReply (m_service, "/control/getProperty",
                                  "{\"returnValue\":true,\"subscribed\":true,\"glanceSupported\":false}", &lserror))
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    if (!m_displayOn)
    {
        // The shell was told the glance would be up; it is not.
        notifySubscribers (DISPLAY_EVENT_OFF);
        backlightOff ();
    }
}

bool DisplayManager::setGlance (bool enable, bool save)
{
    bool result = true;
    const bool changed = (enable != m_glance);

    m_glance = enable;

    // Applied at once to a display that is off: the glance comes up, or goes,
    // and the proximity sensor with it.
    if (changed && !m_displayOn)
    {
        if (glanceWatchesProximity ())
            watchWakeProximity (true);
        else if (!m_wakeGestureArmed)
            watchWakeProximity (false);
        refreshGlance (m_glance ? "glance switched on" : "glance switched off");
    }

    if (changed)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        gchar *payload = g_strdup_printf ("{\"returnValue\":true,\"subscribed\":true,\"glance\":%s}",
                                          m_glance ? "true" : "false");
        if (!LSSubscriptionReply (m_service, "/control/getProperty", payload, &lserror))
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
        g_free (payload);
    }

    if (save)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        gchar *payload = g_strdup_printf ("{\"appId\":\"com.palm.display\",\"key\":\"glance\",\"value\":{\"glance\":%s}}",
                                          m_glance ? "true" : "false");
        result = LSCallOneReply (m_service, URI_PREFS_SET, payload, NULL, NULL, NULL, &lserror);
        g_free (payload);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return result;
}

bool DisplayManager::setGlanceTimeout (int seconds, bool save)
{
    bool result = true;
    const bool changed = (seconds != m_glanceTimeout);

    m_glanceTimeout = seconds;

    // A display that is already off keeps the time it went off at: the new
    // timeout counts from there only as the display next goes off.
    if (changed)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        gchar *payload = g_strdup_printf ("{\"returnValue\":true,\"subscribed\":true,\"glanceTimeout\":%d}",
                                          m_glanceTimeout);
        if (!LSSubscriptionReply (m_service, "/control/getProperty", payload, &lserror))
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
        g_free (payload);
    }

    if (save)
    {
        LSError lserror;
        LSErrorInit (&lserror);
        gchar *payload = g_strdup_printf ("{\"appId\":\"com.palm.display\",\"key\":\"glanceTimeout\",\"value\":{\"glanceTimeout\":%d}}",
                                          m_glanceTimeout);
        result = LSCallOneReply (m_service, URI_PREFS_SET, payload, NULL, NULL, NULL, &lserror);
        g_free (payload);
        if (!result)
        {
            LSErrorPrint (&lserror, stderr);
            LSErrorFree (&lserror);
        }
    }

    return result;
}

/*
 * The proximity sensor and the wake gesture.
 *
 * A gesture from a pocket or a bag must not light the display, and the
 * proximity sensor is what tells. It is not asked when the gesture comes: it
 * listens for as long as the display is off with the gesture armed, and the
 * gesture is decided by what it said last.
 *
 * Asking at the gesture is what Android does, and it does not work on the
 * sensors we have. A sensor started while it is covered cannot be trusted:
 * the Q25's (hx32062se behind MediaTek's sensor hub) takes what it sees at
 * its start as its baseline, says near after 0.2 s and far a second later,
 * still covered, and nothing at the next start; a Mi A1's says nothing at
 * all; a Titan Pocket and a Nexus 5 say far first and near up to 365 ms
 * later. What every one of them does well is report a change while it runs.
 * So it is started when the display goes off, which is in a hand and in the
 * open far more often than not, and followed from there.
 *
 * Two things about a start:
 * - sensorfw hands over the value it last had from inside start(). That
 *   value is from the last time anything listened, however long ago; it is
 *   not a reading and is dropped. The Q25 says nothing when it is started
 *   uncovered, so an old "near" would stay for good.
 * - no reading after a start means clear, as Android has it. A gesture that
 *   comes before the sensor has had WAKE_PROXIMITY_SETTLE_MS waits for the
 *   rest of that time, and the device does not suspend meanwhile.
 *
 * A device without the sensor, or a daemon started with the display off,
 * has nothing to go by and wakes.
 */
#define WAKE_PROXIMITY_SETTLE_MS 500

void DisplayManager::watchWakeProximity (bool watch)
{
    if (!watch)
    {
        endWakeProximityCheck ();
        if (m_wakeProximityWatching && NULL != m_wakeProximitySensor)
            m_wakeProximitySensor->stop ();
        m_wakeProximityWatching = false;
        return;
    }

    if (m_wakeProximityWatching)
        return;

    if (NULL == m_wakeProximitySensor)
    {
        m_wakeProximitySensor = new QProximitySensor(this);
        connect(m_wakeProximitySensor, SIGNAL(readingChanged()),
                this, SLOT(slotWakeProximityChanged()));
    }

    m_wakeProximityReadings = 0;
    m_wakeProximityCovered = false;

    m_wakeProximityWatching = m_wakeProximitySensor->start();
    m_wakeProximitySince = g_get_monotonic_time ();

    if (!m_wakeProximityWatching)
        g_message ("%s: no proximity sensor to check wake gestures against", __PRETTY_FUNCTION__);
}

void DisplayManager::handleWakeGesture ()
{
    const DisplayState state = currentState();

    g_message ("%s: wake gesture from the touch panel (state %d, tap to wake %s)",
               __PRETTY_FUNCTION__, (int) state, m_tapToWake ? "on" : "off");

    // A driver that reports the gesture although it was disarmed.
    if (!m_tapToWake)
        return;

    // Only an off display is woken. Off on a call is the phone at the ear,
    // where the proximity sensor owns the display and a cheek must not.
    if (state != DisplayStateOff && state != DisplayStateOffSuspended)
        return;

    if (m_wakeGesturePending)
        return;

    // The sensor a call holds is running too, and has the say there.
    if (m_proximityEnabled)
    {
        if (m_proximityActivated)
            g_message ("%s: proximity sensor covered, ignoring the wake gesture", __PRETTY_FUNCTION__);
        else
            wakeFromGesture ();
        return;
    }

    if (!m_wakeProximityWatching)
    {
        wakeFromGesture ();
        return;
    }

    const gint64 sinceMs = (g_get_monotonic_time () - m_wakeProximitySince) / 1000;
    if (sinceMs >= 0 && sinceMs < WAKE_PROXIMITY_SETTLE_MS)
    {
        // The display has only just gone off: give the sensor its time.
        m_wakeGesturePending = true;
        m_wakeProximityTimer->start ((guint) (WAKE_PROXIMITY_SETTLE_MS - sinceMs));
        return;
    }

    decideWakeGesture ();
}

void DisplayManager::decideWakeGesture ()
{
    if (m_wakeProximityCovered)
        g_message ("%s: proximity sensor covered, ignoring the wake gesture", __PRETTY_FUNCTION__);
    else
        wakeFromGesture ();
}

void DisplayManager::slotWakeProximityChanged ()
{
    if (NULL == m_wakeProximitySensor)
        return;

    QProximityReading* reading = m_wakeProximitySensor->reading();
    if (NULL == reading)
        return;

    // Not watching yet: this is from inside start(), sensorfw's old value.
    if (!m_wakeProximityWatching)
    {
        g_message ("%s: dropping sensorfw's old value (%s)", __PRETTY_FUNCTION__,
                   reading->close() ? "covered" : "clear");
        return;
    }

    m_wakeProximityCovered = reading->close();
    m_wakeProximityReadings++;
    g_message ("%s: proximity reading %d: %s", __PRETTY_FUNCTION__, m_wakeProximityReadings,
               m_wakeProximityCovered ? "covered" : "clear");

    refreshGlance (m_wakeProximityCovered ? "proximity covered" : "proximity clear");
}

bool DisplayManager::wakeProximityTimeout ()
{
    if (m_wakeGesturePending)
    {
        endWakeProximityCheck ();
        decideWakeGesture ();
    }
    return false;
}

// Drops a gesture that is waiting for the sensor to settle. The sensor
// itself is watchWakeProximity's.
void DisplayManager::endWakeProximityCheck ()
{
    m_wakeGesturePending = false;

    if (m_wakeProximityTimer && m_wakeProximityTimer->running())
        m_wakeProximityTimer->stop ();
}

void DisplayManager::wakeFromGesture ()
{
    const DisplayState state = currentState();

    // The display may have come on, or a call begun, while the sensor was asked.
    if (state != DisplayStateOff && state != DisplayStateOffSuspended)
        return;

    g_message ("%s: wake gesture, switching the display on", __PRETTY_FUNCTION__);

    // What the power key does to an off display: on, or the lock screen, or
    // the dock; and a suspended device is resumed first.
    userTookDisplay ();
    m_currentState->handleEvent (DisplayEventPowerKeyPress);
}


void DisplayManager::setAlsDisabled (bool disable)
{
    g_message ("%s: %s Als", __PRETTY_FUNCTION__, disable ? "Disabling" : "Enabling");
    m_alsDisabled = disable;
    slotAlsEnabled (!disable);
}


bool DisplayManager::touchPanelOn ()
{
#if defined(HAS_NYX)
    InputControl* ic = HostBase::instance()->getInputControlTouchpanel();
    if (NULL != ic)
    {
        m_touchpanelIsOn = true;
        return ic->on();
    }
#endif
    return true;
}

bool DisplayManager::touchPanelOff ()
{
#if defined(HAS_NYX)
    InputControl* ic = HostBase::instance()->getInputControlTouchpanel();
    if (NULL != ic)
    {
        m_touchpanelIsOn = false;
        ic->off();
        touchPanelOffCallback (NULL, NULL, this);
    }
#endif
    return true;
}

bool DisplayManager::touchPanelOffCallback (LSHandle *sh, LSMessage *message, void *ctx)
{
    EMPTY_SCHEMA_RETURN(sh, message);

    DisplayManager *dm = (DisplayManager *)ctx;

    if (!dm->m_displayOn)
    dm->backlightOff();
    else
    g_warning ("%s: display is supposed to be on, not turning off backlight", __PRETTY_FUNCTION__);

    return true;
}

void DisplayManager::backlightOff()
{
    // The glance on a still lit panel: not before the shell has drawn it.
    if (waitForGlanceDraw())
        return;

    // turn vsync off before turning the display off to avoid having the driver hang at swapBuffers
    changeVsyncControl(false);

    LedControl* lcKeypadAndDisplay = HostBase::instance()->getLedControlKeypadAndDisplay();
    if (NULL == lcKeypadAndDisplay) {
        g_message("%s: LedControlKeypadAndDisplay returns NULL", __PRETTY_FUNCTION__);
        // no backlight controller: treat the backlight as off right away so
        // the panel still gets blanked and suspend is not vetoed forever
        setGlanceShown(glanceWanted());
        backlightOffCallback(this);
        return;
    }

    // With the glance the panel stays lit, dimly: it goes into its low-power
    // mode instead of off (backlightOffCallback). m_backlightIsOn still goes
    // false there, as the display is off as far as everything else goes.
    // setBrightness(keypad, display): a display level of -1 is off. The
    // glance is never brighter than the display was: in a dark room the light
    // sensor has the display well under GlanceBrightness.
    setGlanceShown(glanceWanted());
    const int glanceLevel = std::max(1, std::min(m_glanceBrightness, (int) getDisplayBrightness()));
    lcKeypadAndDisplay->setBrightness(0, m_glanceShown ? glanceLevel : -1,
                                      &DisplayManager::backlightOffCallback, this);
}

void DisplayManager::backlightOffCallback (void *ctx)
{
    g_message("%s setting m_backlightIsOn to false", __PRETTY_FUNCTION__);
    DisplayManager *dm = (DisplayManager *)ctx;
    dm->m_backlightIsOn = false;

    // backlight is at zero: now really power the panel down. Only if the
    // display is still meant to be off (a power key press may have raced us).
    if (!dm->m_displayOn)
        dm->updateCompositorDisplayState(false);
}

// Panel power through the compositor.
//
// "Display off" used to only zero the backlight; the panel, DSI link and
// hwcomposer kept running. Besides the power cost, on Halium the kernel's
// DRM suspend path then blanks the panel itself on every suspend attempt
// and unblanks it on resume, and on sargo that DSI blank/unblank talks to
// the touch bus negotiator over QMI, whose IPC wakeup source aborts the
// very suspend that triggered it. Android never hits this because
// SurfaceFlinger powers the display off before suspend; we do the same via
// the compositor: com.webos.surfacemanager/setDisplayState, which ends in
// QPlatformScreen::setPowerState() (DRM DPMS on eglfs-kms, hwcomposer
// setPowerMode on Halium).
//
// Ordering: off = backlight to zero first (backlightOffCallback), then the
// panel; on = panel first, then the backlight (displayOnCallback runs from
// compositorDisplayStateDone). The wait for the compositor's reply is
// bounded by COMPOSITOR_REPLY_TIMEOUT_MS so a missing or hung compositor
// can never keep the backlight down or veto suspend for good.
void DisplayManager::updateCompositorDisplayState(bool on)
{
    LSError lserror;
    LSErrorInit(&lserror);

    // drop whatever is still in flight; the newest request wins
    if (m_compositorTimer->running())
        m_compositorTimer->stop();
    if (m_compositorCallToken != LSMESSAGE_TOKEN_INVALID) {
        LSCallCancel(m_service, m_compositorCallToken, NULL);
        m_compositorCallToken = LSMESSAGE_TOKEN_INVALID;
    }

    // Off with the glance up is the panel's low-power mode: the compositor's
    // "doze", or "dozeSuspend" where the machine says so. The shell redraws
    // the glance each minute, and each frame takes the panel from
    // doze-suspend back to doze. Some panels blank on that step (sargo's
    // s6e3fa7 before its kernel sent the binned LP mode again after LP1:
    // its LP1 command is display-off), so "doze" is the default.
    const bool doze = !on && m_glanceShown;
    m_compositorPendingOn = on;
    m_compositorPendingDoze = doze;
    // With a shell that confirms its draws, "doze" until the glance's face
    // is on the panel: see glanceFaceDrawn().
    m_compositorHeldDoze = doze && m_glanceDozeSuspend && m_glanceDrawers > 0 && !m_glanceFaceDrawn;
    const char *dozeState = (m_glanceDozeSuspend && !m_compositorHeldDoze) ? "dozeSuspend" : "doze";
    const char *state = on ? "on" : (doze ? dozeState : "off");
    gchar *request = g_strdup_printf("{\"state\":\"%s\"}", state);
    g_message("%s: asking the compositor to turn the panel %s", __PRETTY_FUNCTION__, state);

    const bool called = LSCallOneReply(m_service, URI_COMPOSITOR_SET_DISPLAY_STATE, request,
                                       DisplayManager::compositorDisplayStateCallback, this,
                                       &m_compositorCallToken, &lserror);
    g_free(request);
    if (!called) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
        m_compositorCallToken = LSMESSAGE_TOKEN_INVALID;
        compositorDisplayStateDone(on, false);
        return;
    }

    m_compositorTimer->start(COMPOSITOR_REPLY_TIMEOUT_MS);
}

bool DisplayManager::compositorDisplayStateCallback(LSHandle *sh, LSMessage *message, void *ctx)
{
    DisplayManager *dm = (DisplayManager *)ctx;
    bool ok = false;
    bool unsupported = false;

    dm->m_compositorCallToken = LSMESSAGE_TOKEN_INVALID;

    const char *str = LSMessageGetPayload(message);
    json_object *root = str ? json_tokener_parse(str) : NULL;
    if (root) {
        json_object *label = json_object_object_get(root, "returnValue");
        ok = label && json_object_get_boolean(label);
        if (!ok) {
            g_warning("%s: compositor refused: %s", __PRETTY_FUNCTION__, str);
            label = json_object_object_get(root, "errorCode");
            unsupported = label && json_object_is_type(label, json_type_int)
                && (json_object_get_int(label) == COMPOSITOR_ERR_UNSUPPORTED_STATE
                    || json_object_get_int(label) == COMPOSITOR_ERR_INVALID_STATE);
        }
        json_object_put(root);
    }

    // The panel has no low-power mode after all, or the compositor does not
    // know the state (it left the panel on): no glance, a dark panel.
    if (unsupported && dm->m_compositorPendingDoze) {
        dm->glanceRefused();
        return true;
    }

    dm->compositorDisplayStateDone(dm->m_compositorPendingOn, ok);

    // The face was drawn while the compositor took the held "doze".
    if (dm->m_glanceFaceDrawn && dm->m_glanceFaceTimer->running())
        dm->glanceFaceDrawn();
    return true;
}

bool DisplayManager::compositorTimeout()
{
    g_warning("%s: no reply from the compositor within %d ms, carrying on", __PRETTY_FUNCTION__, COMPOSITOR_REPLY_TIMEOUT_MS);
    if (m_compositorCallToken != LSMESSAGE_TOKEN_INVALID) {
        LSCallCancel(m_service, m_compositorCallToken, NULL);
        m_compositorCallToken = LSMESSAGE_TOKEN_INVALID;
    }
    compositorDisplayStateDone(m_compositorPendingOn, false);
    return false;
}

/*
 * The glance's first frame.
 *
 * The display going off with the glance up is announced to the shell
 * (displayOff, "glance": true) and the backlight is then brought down to the
 * glance's level and the panel put in its low-power mode. Done at once, the
 * panel holds what it showed before, the lock screen or an application,
 * dimmed, for as long as the shell takes to draw the glance: a bus round
 * trip and a frame, about 60 ms on a Pixel 3a, and plain to see. So with the
 * panel still lit, the backlight and the panel wait for the shell to say the
 * glance is on it (control/glanceDrawn), for GLANCE_DRAW_TIMEOUT_MS at most.
 *
 * Only where a shell has said it will confirm, with a glanceDrawn
 * subscription, which ends with the shell: a shell that knows nothing of it
 * is not waited for. And not when the glance comes up on a dark panel (back
 * from a covered proximity sensor, the setting switched on): the compositor
 * draws nothing while the panel is off, so there is nothing to wait for.
 *
 * Returns true while waiting: backlightOff() is called again when the shell
 * has drawn, or the wait runs out.
 */
bool DisplayManager::waitForGlanceDraw ()
{
    const bool wait = !m_displayOn && m_backlightIsOn && m_glanceDrawers > 0
                      && !m_glanceDrawn && glanceWanted ();
    if (!wait)
    {
        stopGlanceDrawWait ();
        return false;
    }

    if (!m_glanceDrawTimer->running())
        m_glanceDrawTimer->start(GLANCE_DRAW_TIMEOUT_MS);
    return true;
}

void DisplayManager::stopGlanceDrawWait ()
{
    if (m_glanceDrawTimer && m_glanceDrawTimer->running())
        m_glanceDrawTimer->stop();
    if (m_glanceFaceTimer && m_glanceFaceTimer->running())
        m_glanceFaceTimer->stop();
}

bool DisplayManager::glanceDrawTimeout ()
{
    g_warning ("%s: the shell did not draw the glance within %d ms, dimming anyway",
               __PRETTY_FUNCTION__, GLANCE_DRAW_TIMEOUT_MS);
    m_glanceDrawn = true;
    if (!m_displayOn)
        backlightOff ();
    return false;
}

/*
 * The glance's face. Drawn by the shell on a panel outside its low-power
 * mode, the face shows at the display's level and then at the low-power
 * mode's own, which a Pixel 3a's panel shows as a step in brightness. So a
 * shell that confirms draws the glance's black first ({"face": false}),
 * and its face once the panel is in a doze mode ({"face": true}).
 *
 * In "dozeSuspend" a frame takes the panel to doze for the frame and back
 * again, which shows too. So where the machine wants "dozeSuspend", the
 * panel goes to "doze" first (m_compositorHeldDoze), and to "dozeSuspend"
 * when the face is drawn, or after GLANCE_DRAW_TIMEOUT_MS. A confirmation
 * without "face" says the whole glance is drawn.
 */
void DisplayManager::glanceFaceDrawn ()
{
    m_glanceFaceDrawn = true;
    if (m_glanceFaceTimer->running())
        m_glanceFaceTimer->stop();
    // Only once the compositor has the held "doze": its reply carries on
    // from compositorDisplayStateDone() otherwise.
    if (m_compositorHeldDoze && m_compositorCallToken == LSMESSAGE_TOKEN_INVALID
            && !m_displayOn && m_glanceShown)
        updateCompositorDisplayState (false);
}

bool DisplayManager::glanceFaceTimeout ()
{
    // Drawn already when the compositor's reply did not come.
    if (!m_glanceFaceDrawn)
        g_warning ("%s: the shell did not draw the glance's face within %d ms, suspending the panel anyway",
               __PRETTY_FUNCTION__, GLANCE_DRAW_TIMEOUT_MS);
    glanceFaceDrawn ();
    return false;
}

void DisplayManager::compositorDisplayStateDone(bool on, bool confirmed)
{
    if (m_compositorTimer->running())
        m_compositorTimer->stop();

    // Whether confirmed or not, this is now our best knowledge of the panel;
    // a compositor that is absent must not block the backlight or suspend.
    m_compositorDisplayOn = on;
    g_message("%s: panel %s (%s)", __PRETTY_FUNCTION__, on ? "on" : "off", confirmed ? "confirmed by compositor" : "unconfirmed");

    // the panel is up: now raise the backlight (unless the display went off
    // again while we waited)
    if (on && m_displayOn)
        displayOnCallback(NULL, NULL, this);

    // "doze" held for the glance's face: "dozeSuspend" once it is drawn
    // (glanceFaceDrawn(); compositorDisplayStateCallback() for a face drawn
    // before the compositor answered), or after GLANCE_DRAW_TIMEOUT_MS. Not
    // from here: this is also updateCompositorDisplayState()'s failure path.
    if (!on && m_compositorHeldDoze && !m_displayOn && m_glanceShown
            && !m_glanceFaceTimer->running())
        m_glanceFaceTimer->start(GLANCE_DRAW_TIMEOUT_MS);
}

// The compositor (re)started: its panel power state is back to "on", so
// tell it what we currently want. At boot this is a harmless "on".
bool DisplayManager::compositorServiceNotification(LSHandle *sh, const char *serviceName, bool connected, void *ctx)
{
    DisplayManager *dm = (DisplayManager *)ctx;

    if (connected) {
        g_message("%s: %s is up, syncing panel power (%s)", __PRETTY_FUNCTION__, serviceName,
                  dm->m_displayOn ? "on" : (dm->m_glanceShown ? "glance" : "off"));
        dm->m_compositorDisplayOn = true;
        dm->updateCompositorDisplayState(dm->m_displayOn);
    }

    return true;
}

void DisplayManager::getBearingInfo(double& latitude, double& longitude)
{
    latitude = DisplayManager::s_currentLatitude;
    longitude = DisplayManager::s_currentLongitude;
}

void DisplayManager::setBearingInfo(double latitude, double longitude)
{
    DisplayManager::s_currentLatitude = latitude;
    DisplayManager::s_currentLongitude = longitude;
}

bool DisplayManager::updateCompassBearingInfo(LSHandle* sh, LSMessage* message, void* ctx)
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result = false;

    json_object* label = 0;
    json_object* root = 0;
    int errCode = -1;
    double latitude = 0.0, longitude = 0.0, currentLatitude = 0.0, currentLongitude = 0.0;

    Q_UNUSED(sh);
    Q_UNUSED(ctx);

    // A reply, not a request: {"returnValue": true, "errorCode": 0,
    // "latitude": double, "longitude": double, ...}, or returnValue false with
    // errorCode 2 while no position has been seen yet. Every field is checked
    // below, so the reply is not held to a schema that rejects the rest of it.

    // if we dont have a valid message just return
    if(!message) {
        return false;
    }

    const char* str = LSMessageGetPayload(message);

    if (!str)
        goto error;

    root = json_tokener_parse(str);
    if (!root) {
        goto error;
    }

    // Try to parse the message - These values are set based on the WIKI

    // get the errorCode
    label = json_object_object_get(root, "errorCode");
    if (label) {
        errCode = json_object_get_int (label);
        if(0 != errCode) {
            goto error;
        }
    }

    // get latitude
    label = json_object_object_get(root, "latitude");
    if (label) {
        latitude = json_object_get_double (label);
    }
    else {
        goto error;
    }

    // get longitude
    label = json_object_object_get(root, "longitude");
    if (label) {
        longitude = json_object_get_double (label);
    }
    else {
        goto error;
    }

    // Get the current bearings
    DisplayManager::instance()->getBearingInfo(currentLatitude, currentLongitude);

    // Ensure that we have valid data - then call NYX and update them with the new values
    if(currentLatitude != latitude || currentLongitude != longitude)
    {
        result = DisplayManager::instance()->updateNyxWithLocation(latitude, longitude);
        // If we updated NYX correctly, update our state as well
        if(result)
            DisplayManager::instance()->setBearingInfo(latitude, longitude);
    }

error:
    if (root)
        json_object_put(root);
    return result;
}

void DisplayManager::slotAirplaneModeChanged(bool change)
{
    // If we are coming out of airplane mode then update the compass by requesting a new location
    if(false == change)
    {
        requestCurrentLocation();
    }
}

void DisplayManager::requestCurrentLocation()
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result;

    result = LSCallOneReply (m_service, URI_LBS_GETCACHEDPOS, "{}", &DisplayManager::updateCompassBearingInfo, this, NULL, &lserror);
    if(!result) {
        LSErrorFree(&lserror);
    }
}

bool DisplayManager::updateNyxWithLocation(double latitude, double longitude)
{
    bool result = false;
#ifdef HAS_NYX
    NYXBearingSensorConnector* pBearingSensor = static_cast<NYXBearingSensorConnector *> (NYXConnectorBase::getSensor(NYXConnectorBase::SensorBearing));
    if (pBearingSensor)
    {
        result = pBearingSensor->setLocation(latitude, longitude);
        delete pBearingSensor;
    }
#endif
    return result;
}

bool DisplayManager::alertTimerCallback ()
{
    alert (DISPLAY_ALERT_GENERIC_DEACTIVATED);
    return false;
}

bool DisplayManager::bannerWakeCallback ()
{
    g_message ("%s: banner still active after %d ms, calling on()", __PRETTY_FUNCTION__, BANNER_WAKE_DELAY_MS);
    on ();
    return false;
}

// The state an alert/banner should hand the display back to once it is
// gone. OffSuspended is Off with the device suspended underneath: reporting
// it as Off makes the deactivate path call off(), which OffSuspended turns
// into "restore Off on resume" instead of leaving the display lit.
int DisplayManager::alertRestoreState () const
{
    if (currentState() == DisplayStateOffSuspended)
        return DisplayStateOff;
    return currentState();
}

void DisplayManager::handleDisplayEvent(DisplayEvent event)
{
    m_currentState->handleEvent(event);
}

bool DisplayManager::alert (int state)
{
    g_debug ("%s: got the following message: %i", __FUNCTION__, state);
    switch (state)
    {
        case DISPLAY_BANNER_ACTIVATED:
        case DISPLAY_ALERT_GENERIC_ACTIVATED:
            // Legacy behaviour: an alert or banner lights an off display and
            // ALERT_TIMEOUT / the matching deactivate puts it back to the
            // state it was in (m_alertState) - unless the user takes the
            // display over in between; see userTookDisplay().
            m_alertState = alertRestoreState();
            m_alertIsCall = false;
            if (currentState() != DisplayStateOn
                    && currentState() != DisplayStateOnLocked
                    && currentState() != DisplayStateOnPuck
            && currentState() != DisplayStateDockMode)
            {
                m_alertTimer->start (ALERT_TIMEOUT);
                if (state == DISPLAY_BANNER_ACTIVATED)
                {
                    // Banners are often dismissed again within milliseconds
                    // (cardshell pulses one for a charger disconnect); do
                    // not flash the panel for those, only light it for a
                    // banner that is still up after BANNER_WAKE_DELAY_MS.
                    g_message ("%s: banner while display off, deferring on() by %d ms", __PRETTY_FUNCTION__, BANNER_WAKE_DELAY_MS);
                    m_bannerWakeTimer->start (BANNER_WAKE_DELAY_MS);
                    return true;
                }
                g_message ("%s: calling on due to alert %d", __PRETTY_FUNCTION__, state);
                return on ();
            }
            break;
        case DISPLAY_ALERT_PHONECALL_ACTIVATED:
            if (currentState() != DisplayStateOn
                    && currentState() != DisplayStateOnLocked
                    && currentState() != DisplayStateOnPuck)
            {
                m_alertTimer->start (ALERT_TIMEOUT);
                m_alertState = currentState();
                m_alertIsCall = true;
                g_message ("%s: calling on due to activated phonecall %d", __PRETTY_FUNCTION__, state);
                m_currentState->handleEvent (DisplayEventIncomingCall);
            }
            break;
        case DISPLAY_ALERT_PHONECALL_DEACTIVATED:
            if (!m_onCall) {
                if (m_alertState == DisplayStateOff) {
                    g_message ("%s: calling off due to deactivated phonecall %d", __PRETTY_FUNCTION__, state);
                    off ();
                }
                else if (m_alertState == DisplayStateDim) {
                    g_message ("%s: calling dim due to deactivated phonecall %d", __PRETTY_FUNCTION__, state);
                    dim ();
                }
                m_currentState->handleEvent (DisplayEventIncomingCallDone);
            }
            // The call's claim on the display ends with the call: it has
            // handed the display back above, or the call was answered. Kept,
            // it outlived the call - userTookDisplay() leaves a call's claim
            // alone - and the next deactivation of anything (dismissing the
            // missed call, swiping the last notification) put the display
            // back to the Off the call had found, under the user's hand.
            m_alertIsCall = false;
            m_alertState = DISPLAY_UNDEFINED;
            if (m_alertTimer->running ())
                m_alertTimer->stop ();
            break;
        case DISPLAY_ALERT_GENERIC_DEACTIVATED:
        case DISPLAY_BANNER_DEACTIVATED:
            if (m_bannerWakeTimer->running ())
                m_bannerWakeTimer->stop ();
            if (!m_onCall) {
                if (m_alertState == DisplayStateOff) {
                    g_message ("%s: calling off due to alert %d", __PRETTY_FUNCTION__, state);
                    off ();
                }
                else if (m_alertState == DisplayStateDim) {
                    g_message ("%s: calling dim due to alert %d", __PRETTY_FUNCTION__, state);
                    dim();
                }
            }
            break;
        case DISPLAY_ALERT_CANCEL:
            m_alertState = DISPLAY_UNDEFINED;
            if (m_alertTimer->running ())
                m_alertTimer->stop ();
            if (m_bannerWakeTimer->running ())
                m_bannerWakeTimer->stop ();
            break;
        default:
            break;
    }

    return true;
}

void DisplayManager::lock()
{
    ++m_lockGeneration;
    m_currentState->handleEvent(DisplayEventLockScreen);
}

/*
 * Hands the token in root to luna-authmanager to spend for the caller of
 * message. True if it was handed over, and the caller is answered from
 * cbUnlockTokenSpent(); false (with why) if the request is refused here.
 */
bool DisplayManager::requestTokenUnlock(LSHandle* sh, LSMessage* message, json_object* root,
                                        bool turnOn, const char*& errorText)
{
    json_object* tokenObj = 0;
    if (!json_object_object_get_ex(root, "token", &tokenObj) ||
        !json_object_is_type(tokenObj, json_type_string) ||
        json_object_get_string_len(tokenObj) == 0) {
        errorText = "A passcode is set: unlocking takes the token from matchDevicePasscode";
        return false;
    }

    // The token is bound to whoever matched the passcode; it is spent on
    // behalf of whoever is asking now, and the two have to be the same.
    const char* requester = LSMessageGetSenderServiceName(message);
    if (!requester || !*requester) {
        errorText = "Unlocking takes a caller with a service name";
        return false;
    }

    json_object* req = json_object_new_object();
    json_object_object_add(req, "token", json_object_new_string(json_object_get_string(tokenObj)));
    json_object_object_add(req, "requester", json_object_new_string(requester));
    json_object_object_add(req, "purpose", json_object_new_string("unlock"));

    PendingUnlock* p = new PendingUnlock{this, sh, message, LSMESSAGE_TOKEN_INVALID, m_lockGeneration, turnOn};
    LSMessageRef(message);

    LSError lserror;
    LSErrorInit(&lserror);
    bool sent = LSCallOneReply(sh, "luna://com.webos.service.auth/consumeUnlockToken",
                               json_object_to_json_string(req), DisplayManager::cbUnlockTokenSpent,
                               p, &p->call, &lserror);
    json_object_put(req);

    if (!sent) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
        LSMessageUnref(message);
        delete p;
        errorText = "Cannot reach the authentication manager";
        return false;
    }

    m_pendingUnlocks.push_back(p);
    return true;
}

bool DisplayManager::cbUnlockTokenSpent(LSHandle*, LSMessage* reply, void* ctx)
{
    PendingUnlock* p = static_cast<PendingUnlock*>(ctx);

    // Only {"returnValue": true, "valid": true} unlocks; an error, or the
    // hub's reply for authmanager going away, does not.
    bool valid = false;
    const char* payload = LSMessageGetPayload(reply);
    json_object* root = payload ? json_tokener_parse(payload) : 0;
    if (root && json_object_is_type(root, json_type_object)) {
        json_object* rv = 0;
        json_object* v = 0;
        valid = json_object_object_get_ex(root, "returnValue", &rv) &&
                json_object_is_type(rv, json_type_boolean) && json_object_get_boolean(rv) &&
                json_object_object_get_ex(root, "valid", &v) &&
                json_object_is_type(v, json_type_boolean) && json_object_get_boolean(v);
    }
    if (root)
        json_object_put(root);

    p->dm->finishTokenUnlock(p, valid);
    return true;
}

void DisplayManager::finishTokenUnlock(PendingUnlock* p, bool valid)
{
    std::vector<PendingUnlock*>::iterator it =
        std::find(m_pendingUnlocks.begin(), m_pendingUnlocks.end(), p);
    if (it != m_pendingUnlocks.end())
        m_pendingUnlocks.erase(it);

    const char* answer = "{\"returnValue\":true}";
    if (!valid) {
        g_warning("%s: unlock refused: the token was not good", __PRETTY_FUNCTION__);
        answer = "{\"returnValue\":false,\"errorCode\":2,\"errorText\":\"Unlock refused\"}";
    }
    else if (p->lockGeneration != m_lockGeneration) {
        // Locked again while the token was being checked: that lock wins.
        g_warning("%s: unlock refused: locked again meanwhile", __PRETTY_FUNCTION__);
        answer = "{\"returnValue\":false,\"errorCode\":3,\"errorText\":\"Locked again\"}";
    }
    else {
        g_message("%s: token accepted, calling unlock()", __PRETTY_FUNCTION__);
        if (p->turnOn)
            on();
        unlock();
    }

    LSError lserror;
    LSErrorInit(&lserror);
    if (!LSMessageReply(p->sh, p->message, answer, &lserror)) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }
    LSMessageUnref(p->message);
    delete p;
}

void DisplayManager::unlock()
{
    userTookDisplay();
    m_currentState->handleEvent(DisplayEventUnlockScreen);
}

/*
 * An alert or banner that lights an off display remembers the state to hand
 * it back to (m_alertState), and does so when it is deactivated or when
 * ALERT_TIMEOUT runs out. That is right while nobody touches the device: a
 * banner lights the screen for a moment and it goes dark again.
 *
 * It is wrong once the user has picked the device up. The remembered state
 * outlived the alert that set it: a notification wakes the display, the user
 * unlocks and uses the device, and when they swipe the last notification
 * away the cardshell reports banner-deactivated - and the display, still
 * believing it was lit only for that banner, turned itself off in their
 * hands. The same happened through the alert timer six seconds after an
 * alert if the user was already busy.
 *
 * So the moment the user acts - touch, a key, the power key, unlocking - the
 * display is theirs, and the normal inactivity timeouts decide when it goes
 * off. Incoming calls keep their own rules, on the call's deactivation.
 */
void DisplayManager::userTookDisplay()
{
    if (m_alertIsCall)
        return;
    if (m_alertState != DISPLAY_UNDEFINED)
        g_message ("%s: user activity, an alert no longer owns the display", __PRETTY_FUNCTION__);
    m_alertState = DISPLAY_UNDEFINED;
    if (m_alertTimer && m_alertTimer->running ())
        m_alertTimer->stop ();
    if (m_bannerWakeTimer && m_bannerWakeTimer->running ())
        m_bannerWakeTimer->stop ();
}


bool DisplayManager::on (sptr<Event> event)
{
    LSError lserror;
    LSErrorInit(&lserror);

    m_lastEvent = Time::curTimeMs();
    if (currentState() == DisplayStateOn
        || currentState() == DisplayStateOnLocked
            || currentState() == DisplayStateOnPuck)
    return true;

    m_currentState->handleEvent (DisplayEventApiOn, event);
    return true;

}

bool DisplayManager::off (sptr<Event> event)
{

    // Disabling this for now in Dartfish, as we for now are using Emergency Mode for the Full Screen FLASH player
//    // in emergency mode do not allow the off state
//    if (SystemUiController::instance()->isInEmergencyMode ())
//        return true;

    m_lastEvent = Time::curTimeMs();

    if (isDNAST())
        return true;

    if (currentState() == DisplayStateOff
        || currentState() == DisplayStateOffOnCall)
    return true;

    m_currentState->handleEvent (DisplayEventApiOff, event);

    return true;
}

bool DisplayManager::dim (sptr<Event> event)
{
    // in emergency mode do not allow the dim state
    // if (SystemUiController::instance()->isInEmergencyMode ())
        // return true;

    m_lastEvent = Time::curTimeMs() - m_dimTimeout;
    if (currentState() == DisplayStateDim)
        return true;

    m_currentState->handleEvent (DisplayEventApiDim, event);

    return true;
}

bool DisplayManager::dock()
{
    LSError lserror;
    LSErrorInit(&lserror);

    m_lastEvent = Time::curTimeMs();
    if (currentState() == DisplayStateDockMode)
    return true;

    m_currentState->handleEvent (DisplayEventApiDock, NULL);
    return true;

}


bool DisplayManager::undock()
{
    LSError lserror;
    LSErrorInit(&lserror);
    g_debug ("Undock api called");

    m_lastEvent = Time::curTimeMs();
    if (currentState() != DisplayStateDockMode) {
        g_debug ("Display not in dock mode, so returning true");
        return true;
    }

    g_debug ("Display in dock mode, sending ApiUndock event") ;
    m_currentState->handleEvent (DisplayEventApiUndock, NULL);
    return true;

}


bool DisplayManager::power()
{
    LSError lserror;
    LSErrorInit(&lserror);
    bool result;

    result = LSSignalSend(m_service, URI_DISPLAY_POWER_KEY_SIGNAL, JSON_DISPLAY_POWER_KEY_SIGNAL, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }
    m_dropPowerKey = true;

    return false;
}

bool DisplayManager::isOn() const
{
    return (currentState() == DisplayStateOn
            || currentState() == DisplayStateOnLocked
            || currentState() == DisplayStateOnPuck
        || currentState() == DisplayStateDockMode);
}


void DisplayManager::changeDisplayState (DisplayState newState, DisplayState oldState, DisplayEvent displayEvent, sptr<Event> event)
{
    m_lastEvent = Time::curTimeMs();
    m_currentState = m_displayStates[newState];

    switch (newState) {
        case DisplayStateOff:
        case DisplayStateOffOnCall:
        case DisplayStateOn:
        case DisplayStateOnLocked:
        case DisplayStateDim:
        case DisplayStateOnPuck:
        case DisplayStateDockMode:
        case DisplayStateOffSuspended:
            m_currentState->enter (oldState, displayEvent, event);
            break;
        default:
            g_warning("%s: unhandled state %d", __PRETTY_FUNCTION__, newState);
            break;
    }
}

void DisplayManager::emitDisplayStateChange (int displaySignal)
{
    switch (displaySignal) {
    case DISPLAY_SIGNAL_OFF:
        Q_EMIT signalDisplayStateChange (DISPLAY_SIGNAL_OFF);
        break;
    case DISPLAY_SIGNAL_ON:
        Q_EMIT signalDisplayStateChange (DISPLAY_SIGNAL_ON);
        break;
    case DISPLAY_SIGNAL_DIM:
        Q_EMIT signalDisplayStateChange (DISPLAY_SIGNAL_DIM);
        break;
    case DISPLAY_SIGNAL_DOCK:
        Q_EMIT signalDisplayStateChange (DISPLAY_SIGNAL_DOCK);
        break;
    case DISPLAY_SIGNAL_OFF_ON_CALL:
        Q_EMIT signalDisplayStateChange (DISPLAY_SIGNAL_OFF_ON_CALL);
        break;
    default:
        g_warning("%s: invalid display signal %d", __PRETTY_FUNCTION__, displaySignal);
        break;
    }
}

bool DisplayManager::unlockRequiresToken() const
{
    // A passcode is set, so only a token for it unlocks over the bus. Not
    // unlockRequiresPasscode(): a pending EAS policy with no passcode set
    // yet has no secret to earn a token with, and the lock screen has to
    // be able to let its owner in to set one.
    return m_passcodeSet;
}

bool DisplayManager::unlockRequiresPasscode() const
{
    // Fed by the getDeviceLockMode subscription (see cbDeviceLockModeChanged):
    // in-process this used to ask Security and EASPolicyManager directly, but
    // those live in luna-authmanager now. "pending" policy state is treated
    // as requiring a passcode even before one is set - same fail-toward-
    // locked bias the old policyPending()/passwordRequired() check had.
    return m_unlockRequiresPasscode;
}

/*
 * Called once the lock mode is known. Lets through an unlock that was
 * refused only because it was not known yet - and only that one, once:
 * a passcode (or a pending policy that wants one), any lock() since the
 * refusal, or the state machine having moved on all drop it, so the
 * passcode case stays exactly as locked as before.
 */
void DisplayManager::releaseDeferredUnlock()
{
    if (!m_unlockDeferred)
        return;
    m_unlockDeferred = false;

    if (m_unlockRequiresPasscode)
        return;
    if (m_lockState != DisplayLockLocked)
        return;
    if (m_lockGeneration != m_deferredUnlockGeneration)
        return;
    if (!m_currentState || currentState() != m_deferredUnlockState)
        return;

    g_message("%s: no passcode set, releasing the deferred unlock", __PRETTY_FUNCTION__);
    m_currentState->handleEvent(DisplayEventUnlockScreen);
}

bool DisplayManager::cbDeviceLockModeChanged(LSHandle* handle, LSMessage* message, void* ctx)
{
    DisplayManager* dm = (DisplayManager*) ctx;

    const char* payload = LSMessageGetPayload(message);
    if (!payload)
        return true;

    json_object* root = json_tokener_parse(payload);
    if (!root)
        return true;

    // Only a payload that actually carries the state may change our answer:
    // the hub's service-went-down error reply has neither field, and treating
    // it as "no passcode" would briefly unlock the device during an
    // auth-service bounce.
    json_object* prop = json_object_object_get(root, "lockMode");
    if (prop) {
        std::string lockMode = json_object_get_string(prop);
        std::string policyState = "none";
        prop = json_object_object_get(root, "policyState");
        if (prop)
            policyState = json_object_get_string(prop);

        // A pending policy only demands a passcode if it actually requires
        // one - the same policyPending() && passwordRequired() check the
        // in-process code made. Absent field (older authmanager) stays
        // fail-closed.
        bool policyRequiresPassword = true;
        prop = json_object_object_get(root, "policyRequiresPassword");
        if (prop)
            policyRequiresPassword = json_object_get_boolean(prop);

        dm->m_unlockRequiresPasscode = (lockMode != "none") ||
            (policyState == "pending" && policyRequiresPassword);
        dm->m_passcodeSet = (lockMode != "none");
        dm->m_lockModeKnown = true;
        dm->releaseDeferredUnlock();
    }

    json_object_put(root);
    return true;
}

bool DisplayManager::updateLockState (DisplayLockState lockState, DisplayState displayState, DisplayEvent displayEvent)
{
    if (lockState != m_lockState) {
        /*
         * Decide whether the unlock is allowed *before* committing m_lockState.
         *
         * It used to be assigned at the top of this block, ahead of the check
         * below, so a refused unlock left it reading "unlocked" while the shell
         * was still showing the lock screen. lock() only posts
         * DisplayEventLockScreen into the display state machine, which is a
         * no-op when that machine is already locked, so nothing ever put
         * m_lockState back. Every later unlock request then compared equal to
         * the cached state, skipped the switch entirely and returned success
         * without firing handleLockStateChange - the shell was told nothing and
         * could not be unlocked again short of restarting the display manager.
         *
         * This has to stay inside the "state actually changed" test: hoisting
         * it out makes the guard run on every no-op unlock request too, and
         * with unlockRequiresPasscode() stuck true that turns each one into a
         * spurious lock() instead of the silent success it used to be.
         */
        if (DisplayLockUnlocked == lockState &&
            unlockRequiresPasscode() &&
            displayEvent != DisplayEventUnlockScreen &&
            !isOnCall())
        {
            g_warning("%s: Can't unlock as we have a passcode set", __PRETTY_FUNCTION__);
            lock();
            if (!m_lockModeKnown) {
                // Only "set" because luna-authmanager has not answered yet
                // (m_unlockRequiresPasscode starts out true). Without this
                // the boot-time DisplayOn enter, which always runs before
                // that answer, leaves a device with no passcode locked for
                // good: nothing else asks for the unlock again.
                g_message("%s: lock mode not known yet, unlock deferred", __PRETTY_FUNCTION__);
                m_unlockDeferred = true;
                m_deferredUnlockGeneration = m_lockGeneration;
                m_deferredUnlockState = currentState();
            }
            return false;
        }

        m_lockState = lockState;
        switch (lockState) {
            case DisplayLockLocked:
                {
                    if(!Settings::LunaSettings()->disableLocking)
                    {
                        g_debug ("%s: firing DISPLAY_LOCK_SCREEN", __PRETTY_FUNCTION__);
                        handleLockStateChange(DISPLAY_LOCK_SCREEN, displayEvent);
                    }
                }
                break;
            case DisplayLockUnlocked:
                {
                    /* The passcode check already ran above, before m_lockState
                     * was committed. */
                    g_debug ("%s: firing DISPLAY_UNLOCK_SCREEN", __PRETTY_FUNCTION__);
                    handleLockStateChange(DISPLAY_UNLOCK_SCREEN, displayEvent);
                }
                break;
            case DisplayLockDockMode:
                {
                    g_debug ("%s: firing DISPLAY_DOCK_SCREEN", __PRETTY_FUNCTION__);
                    handleLockStateChange(DISPLAY_DOCK_SCREEN, displayEvent);
                }
                break;
            default:
                g_warning("%s: Unknown lock state %d", __PRETTY_FUNCTION__, lockState);
                break;
        }
    }

    return true;
}

void DisplayManager::handleLockStateChange(int state, int displayEvent)
{
    bool result;
    gchar *payload;
    const gchar *stateStr = "undefined";
    const gchar *event = "undefined";
    LSError lserror;

    LSErrorInit(&lserror);

    g_debug("%s: state %d displayEvent %d", __PRETTY_FUNCTION__, state, displayEvent);

    switch (state) {
    case DISPLAY_LOCK_SCREEN:
        stateStr = "locked";
        break;
    case DISPLAY_UNLOCK_SCREEN:
        stateStr = "unlocked";
        break;
    case DISPLAY_DOCK_SCREEN:
        stateStr = "dockmode";
        break;
    default:
        break;
    }

    switch (displayEvent) {
    case DisplayEventPowerKeyPress:
        event = "powerkey-pressed";
        break;
    case DisplayEventPowerKeyHold:
        event = "powerkey-hold";
        break;
    case DisplayEventOnPuck:
        event = "on-puck";
        break;
    case DisplayEventOffPuck:
        event = "off-puck";
        break;
    case DisplayEventUsbIn:
        event = "usb-in";
        break;
    case DisplayEventUsbOut:
        event = "usb-out";
        break;
    case DisplayEventIncomingCall:
        event = "incoming-call";
        break;
    case DisplayEventIncomingCallDone:
        event = "incoming-call-done";
        break;
    case DisplayEventOnCall:
        event = "on-call";
        break;
    case DisplayEventOffCall:
        event = "off-call";
        break;
    case DisplayEventSliderOpen:
        event = "slider-open";
        break;
    case DisplayEventSliderClose:
        event = "slider-close";
        break;
    case DisplayEventAlsChange:
        event = "als-change";
        break;
    case DisplayEventProximityOn:
        event = "proximity-on";
        break;
    case DisplayEventProximityOff:
        event = "proxyimity-off";
        break;
    case DisplayEventApiOn:
        event = "api-on";
        break;
    case DisplayEventApiDim:
        event = "api-dim";
        break;
    case DisplayEventApiOff:
        event = "api-off";
        break;
    case DisplayEventUserActivity:
        event = "user-activity";
        break;
    case DisplayEventUpdateBrightness:
        event = "update-brightness";
        break;
    case DisplayEventLockScreen:
        event = "lock-screen";
        break;
    case DisplayEventUnlockScreen:
        event = "unlock-screen";
        break;
    case DisplayEventTimeout:
        event = "timeout";
        break;
    case DisplayEventApiDock:
        event = "api-dock";
        break;
    case DisplayEventApiUndock:
        event = "api-undock";
        break;
    case DisplayEventPowerdSuspend:
        event = "powerd-suspend";
        break;
    case DisplayEventPowerdResume:
        event = "powerd-resume";
        break;
    case DisplayEventUserActivityExternalInput:
        event = "activity-external-input";
        break;
    case DisplayEventHomeKeyPress:
        event = "homekey-pressed";
        break;
    default:
        break;
    }

    payload = g_strdup_printf("{\"returnValue\":true,\"lockState\":\"%s\",\"event\":\"%s\"}",
                              stateStr, event);

    // Post all events to private bus
    result = LSSubscriptionPost (m_service, "/control", "lockStatus", payload, &lserror);
    if (!result)
    {
        LSErrorPrint (&lserror, stderr);
        LSErrorFree (&lserror);
    }

    g_free(payload);
}

void DisplayManager::displayOn(bool als)
{
    bool wasDisplayOffBefore = !m_displayOn;

    m_displayOn = true;
    watchWakeProximity (false);
    disarmGlanceAlarm ();
    stopGlanceDrawWait ();

    g_message("%s", __PRETTY_FUNCTION__);

    if (wasDisplayOffBefore) {
        if (!als) {
            // If display is "turned on" due to ALS/brightness
            // change, we shouldn't notify the subscribers
            if (currentState() == DisplayStateDockMode)
                notifySubscribers (DISPLAY_EVENT_DOCKMODE);
            else
                notifySubscribers (DISPLAY_EVENT_ON);
        }

        // power the panel up first; the backlight follows from
        // compositorDisplayStateDone (or after the bounded wait)
        setGlanceShown(false);
        updateCompositorDisplayState(true);
    }
    else {
        displayOnCallback(NULL, NULL, this);
    }
}

bool DisplayManager::displayOnCallback(LSHandle *handle, LSMessage *message, gpointer context)
{
    Q_UNUSED(handle);
    Q_UNUSED(message);

    DisplayManager *dm = static_cast<DisplayManager*>(context);

    // backlight has to be turned on first, On completion,
    // the callback will turn on the touchpanel
    dm->backlightOn (dm->getDisplayBrightness(), dm->getKeypadBrightness());

    if (Preferences::instance()->isAlsEnabled() &&
        !dm->m_alsDisabled &&
            Settings::LunaSettings()->uiType != Settings::UI_MINIMAL)
        dm->m_als->start();

    return true;
}

void DisplayManager::displayDim()
{
    m_displayOn = true;
    int b = getDisplayBrightness();

    g_message("%s", __PRETTY_FUNCTION__);

    b /= 10;
    if (b < MINIMUM_DIMMED_BRIGHTNESS)
    b = MINIMUM_DIMMED_BRIGHTNESS;

    // backlight has to be turned on first, On completion,
    // the callback will turn on the touchpanel
    backlightOn (b, 0);

    // update navi brightness
    // CoreNaviManager::instance()->updateBrightness (0);

    notifySubscribers (DISPLAY_EVENT_DIMMED);

    m_als->stop();
}


void DisplayManager::displayOff()
{
    bool wasDisplayOnBefore = m_displayOn;
    g_message("%s", __PRETTY_FUNCTION__);

    // The one moment the wake gesture setting is brought to the panel
    // unasked: it is still awake, and about to be put to sleep. Also when
    // the setting did not change, as a driver may drop it over a resume or
    // a firmware reload.
    if (wasDisplayOnBefore)
    {
        armWakeGesture ();
        // And from here the proximity sensor is listened to, so that a
        // gesture finds its answer waiting, and a glance knows a pocket.
        watchWakeProximity (m_wakeGestureArmed || glanceWatchesProximity ());

        // What took the glance down last time is over: the display was on.
        m_glanceTimedOut = false;
        m_glanceDismissed = false;
        disarmGlanceAlarm ();
        if (glanceWatchesProximity () && m_glanceTimeout > 0)
            armGlanceAlarm (m_glanceTimeout);
    }

    m_displayOn = false;

    if (wasDisplayOnBefore)
        notifySubscribers (DISPLAY_EVENT_OFF);

    if (m_penDown) {
        m_drop_pen = true;
    }

    // whatever the state was, the backlight has to be turned off before we
    // blank the panel; backlightOffCallback sends the compositor request
    displayOffCallback(NULL, NULL, this);
}

bool DisplayManager::displayOffCallback(LSHandle *handle, LSMessage *message, gpointer context)
{
    Q_UNUSED(handle);
    Q_UNUSED(message);

    DisplayManager *dm = static_cast<DisplayManager*>(context);

    // touch panel has to be turned off first. On completion, the
    // callback will turn off the backlight
    dm->touchPanelOff();

    dm->m_als->stop();

    return true;
}

void DisplayManager::handleTouchEvent()
{
    handleUserActivity();
}

void DisplayManager::handleUserActivity()
{
    m_lastEvent = Time::curTimeMs();
    userTookDisplay();
    if (currentState() == DisplayStateDim) {
        g_message("%s: sending user activity event", __PRETTY_FUNCTION__);
        m_currentState->handleEvent(DisplayEventUserActivity);
    }

    if ((currentState() == DisplayStateOn || currentState() == DisplayStateOnPuck) && !m_activity->running()) {
        m_activity->start(m_activityTimeout);
        notifySubscribers(DISPLAY_EVENT_ACTIVE);
    }
}

bool DisplayManager::allowSuspend()
{
    // allow suspend when state is off, the backlight is really off and the
    // panel has been powered down (or the compositor wait has expired), so
    // the kernel does not have to blank/unblank the panel on every attempt.
    // ... and no wake gesture is waiting for the proximity sensor's verdict.
    return currentState() == DisplayStateOff && !m_backlightIsOn && !m_compositorDisplayOn
        && !m_wakeGesturePending && !m_glanceTickAwake;
}


/* Driver names the power key's interrupt and device go by. gpio-keys covers
 * the power button on most boards; a PMIC's own power key shows up under its
 * own name - "pwrkey" on Rockchip and Qualcomm, "mtk-pmic-keys" on MediaTek. */
static bool isPowerKeyName(const char *name)
{
    return strstr(name, "gpio-keys") != NULL ||
           strstr(name, "pwrkey") != NULL ||
           strstr(name, "pmic-keys") != NULL ||
           strstr(name, "KEY_POWER") != NULL;
}

/**
 * @brief Is the power key the only thing this board is armed to wake on?
 */
static bool onlyPowerKeyCanWake()
{
    static const char *dirs[] = {
        "/sys/devices/platform",
        NULL
    };

    int armed = 0;
    int armedPowerKey = 0;

    for (int d = 0; dirs[d]; d++) {
        GDir *dir = g_dir_open(dirs[d], 0, NULL);

        if (!dir)
            continue;

        const gchar *name;

        while ((name = g_dir_read_name(dir)) != NULL) {
            gchar *path = g_build_filename(dirs[d], name, "power", "wakeup", NULL);
            gchar *value = NULL;

            if (g_file_get_contents(path, &value, NULL, NULL)) {
                if (g_str_has_prefix(g_strstrip(value), "enabled")) {
                    armed++;

                    if (isPowerKeyName(name))
                        armedPowerKey++;
                }

                g_free(value);
            }

            g_free(path);
        }

        g_dir_close(dir);
    }

    return armed > 0 && armed == armedPowerKey;
}

/*
 * The power key's interrupt count, taken when the display enters OffSuspended. On a kernel that cannot say which
 * interrupt woke it (no /sys/power/pm_wakeup_irq, as the 3.4 kernels of the Exynos 5420 tablets), comparing that
 * count across the suspend is the only direct evidence there is.
 */
static bool s_powerKeyIrqKnown = false;
static unsigned long s_powerKeyIrqCount = 0;

/**
 * @brief Total interrupt count of every IRQ line that belongs to the power key.
 *
 * The lines are found by name in /proc/interrupts, but the counts are taken from the "intr" line of /proc/stat:
 * /proc/interrupts only has a column for each CPU that is online at the time, and a board that hotplugs CPUs
 * (the Exynos 5420 tablets run on one core when idle, on four when busy) would see the sum change between the
 * suspend and the resume without a single interrupt. /proc/stat sums over every CPU.
 *
 * @return false when no power key line exists, or /proc/stat has no count for it.
 */
static bool readPowerKeyIrqCount(unsigned long *total)
{
    gchar *interrupts = NULL;
    gchar *stat = NULL;
    GArray *irqs = g_array_new(FALSE, FALSE, sizeof(guint));
    bool found = false;

    if (g_file_get_contents("/proc/interrupts", &interrupts, NULL, NULL)) {
        gchar **lines = g_strsplit(interrupts, "\n", -1);

        for (int i = 0; lines && lines[i]; i++) {
            const gchar *colon = strchr(lines[i], ':');

            if (!colon || !isPowerKeyName(colon + 1))
                continue;

            /* Only numbered lines ("530: ..."): IPI0, Err and the like are not IRQs /proc/stat counts. */
            char *end = NULL;
            const guint64 irq = g_ascii_strtoull(lines[i], &end, 10);

            /* An IRQ number is far below this; the bound keeps the "+ 2" field index below from wrapping. */
            if (end != lines[i] && end == colon && irq < 65536) {
                const guint n = (guint) irq;
                g_array_append_val(irqs, n);
            }
        }

        g_strfreev(lines);
        g_free(interrupts);
    }

    if (irqs->len > 0 && g_file_get_contents("/proc/stat", &stat, NULL, NULL)) {
        gchar **lines = g_strsplit(stat, "\n", -1);

        for (int i = 0; lines && lines[i]; i++) {
            if (!g_str_has_prefix(lines[i], "intr "))
                continue;

            /* "intr <total> <irq 0> <irq 1> ...": the count of IRQ n is field n + 2. */
            gchar **fields = g_strsplit(lines[i], " ", -1);
            const guint nfields = g_strv_length(fields);
            unsigned long sum = 0;
            bool all = true;

            for (guint k = 0; k < irqs->len; k++) {
                const guint field = g_array_index(irqs, guint, k) + 2;

                if (field >= nfields) {
                    all = false;
                    break;
                }

                sum += strtoul(fields[field], NULL, 10);
            }

            g_strfreev(fields);

            if (all) {
                *total = sum;
                found = true;
            }

            break;
        }

        g_strfreev(lines);
        g_free(stat);
    }

    g_array_free(irqs, TRUE);

    return found;
}

void DisplayManager::notePowerKeyIrqCount()
{
    s_powerKeyIrqKnown = readPowerKeyIrqCount(&s_powerKeyIrqCount);
}

/**
 * @brief Did the power key bring the device out of suspend?
 *
 * The press that wakes the SoC is consumed as the wakeup interrupt and never
 * reaches userspace: measured on a PinePhone Pro, the kernel logged "PM:
 * suspend exit" and the first key event arrived three seconds later, from a
 * second press. A short tap therefore appeared to do nothing, and the device
 * only woke if the key was still held when the input subsystem came back.
 *
 * So the key event cannot be what decides whether to light the display. Ask
 * the kernel instead which interrupt woke it, and resolve that number to the
 * driver that owns it. Matching on the name rather than a fixed number keeps
 * this working on any board - the IRQ number for the same button differs
 * between devices and between kernels.
 */
bool DisplayManager::wokeOnPowerKey()
{
    gchar *irqStr = NULL;
    int irq = 0;

    if (g_file_get_contents("/sys/power/pm_wakeup_irq", &irqStr, NULL, NULL)) {
        irq = atoi(irqStr);
        g_free(irqStr);
    }

    if (irq <= 0) {
        /*
         * Not every kernel accounts for what woke it. On a PinePhone Pro
         * (rk3399) pm_wakeup_irq reads back empty and every wakeup_count in
         * /sys/kernel/debug/wakeup_sources stays at zero, even across a
         * resume the power key demonstrably caused.
         *
         * Fall back on what the board was armed to wake on. If the only
         * device permitted to wake it is the power key then the power key is
         * what woke it, and the press is lost either way. A board that also
         * arms an RTC or the modem gets no answer here rather than a wrong
         * one, and behaves as before.
         *
         * That guess is wrong where the armed wake sources are not direct children of /sys/devices/platform: the
         * Exynos 5420 tablets arm the power key there and the RTC, the charger and the Wi-Fi chip further down,
         * so it concluded "power key" for every wake, and the Wi-Fi interrupt that ends a suspend every 20 seconds
         * lit the panel for a minute each time. When the power key's own interrupt counter is readable, use it:
         * the key woke the device if its count moved since the display entered OffSuspended.
         */
        unsigned long now = 0;

        if (s_powerKeyIrqKnown && readPowerKeyIrqCount(&now))
            return now != s_powerKeyIrqCount;

        return onlyPowerKeyCanWake();
    }

    gchar *interrupts = NULL;

    if (!g_file_get_contents("/proc/interrupts", &interrupts, NULL, NULL))
        return false;

    bool isPowerKey = false;
    gchar **lines = g_strsplit(interrupts, "\n", -1);

    for (int i = 0; lines && lines[i]; i++) {
        gchar *colon = strchr(lines[i], ':');

        if (!colon)
            continue;

        *colon = '\0';

        if (atoi(g_strstrip(lines[i])) != irq)
            continue;

        /* The tail of the line is the driver name the IRQ was requested with. */
        isPowerKey = isPowerKeyName(colon + 1);
        break;
    }

    g_strfreev(lines);
    g_free(interrupts);

    return isPowerKey;
}

void DisplayManager::setSuspended (bool suspended) {

    if (suspended)
        m_currentState->handleEvent(DisplayEventPowerdSuspend);
    else
        m_currentState->handleEvent(DisplayEventPowerdResume);

    g_message("%s: Device is %s", __PRETTY_FUNCTION__, suspended ? "suspended" : "not suspended");
}

bool DisplayManager::s_forceVsyncDisable = false;
bool DisplayManager::s_vsyncEnabled = true;

void DisplayManager::forceVsyncOff(bool forceNoVsync)
{
    if (s_forceVsyncDisable == forceNoVsync)
        return;

    if (forceNoVsync) {
        // turn off vsync before disabling vsync control
        // make sure to back up the state first so that this call
        // doesn't corrupt it
        bool wasEnabled = s_vsyncEnabled;
        changeVsyncControl(false);
        s_vsyncEnabled = wasEnabled;
        s_forceVsyncDisable = forceNoVsync;
    } else {
        s_forceVsyncDisable = forceNoVsync;
        changeVsyncControl(s_vsyncEnabled);
    }
}

bool DisplayManager::isVsyncOff()
{
    return s_forceVsyncDisable || !s_vsyncEnabled;
}

void DisplayManager::changeVsyncControl(bool enable)
{
    if (Settings::LunaSettings()->forceSoftwareRendering)
        return;

    s_vsyncEnabled = enable;

    if (s_forceVsyncDisable)
        return;
}

void DisplayManager::handlePowerKey(bool pressed)
{
    g_message("%s: got power key event (pressed %d, state %d)", __PRETTY_FUNCTION__, pressed, currentState());
    if (pressed)
        updateState(DISPLAY_EVENT_POWER_BUTTON_DOWN);
    else if (!m_dropPowerKey)
        updateState(DISPLAY_EVENT_POWER_BUTTON_UP);
}

bool DisplayManager::isBootFinished() const
{
    return m_bootFinished;
}

void DisplayManager::wakeupDevice(const char *reason)
{
    LSError lserror;
    gchar* payload;

    LSErrorInit(&lserror);
    payload = g_strdup_printf("{\"reason\":\"%s\"}", reason);
    if (!LSCallOneReply (m_service, "luna://com.webos.service.sleep/com/palm/power/resume", payload, NULL, NULL, NULL, &lserror)) {
        LSErrorPrint(&lserror, stderr);
        LSErrorFree(&lserror);
    }

    g_free(payload);
}
