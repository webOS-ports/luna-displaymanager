/* @@@LICENSE
 *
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

/*
 * Glance.
 *
 * With the glance setting on, on a machine whose panel has a low-power mode,
 * a display that goes off asks the compositor for "doze" instead of
 * "off" and leaves the backlight at the glance level, and says so to the
 * shell ("glance": true on displayOff and in the status). A compositor that
 * answers ERR_UNSUPPORTED_STATE takes the glance away: the panel goes dark
 * after all.
 *
 * The backlight level is not checked here: on the build host the LED control
 * has no nyx device behind it, so no level reaches fakehw.
 */

#include "fixture.h"
#include "fakeproximity.h"
#include "InputEventMonitor.h"

#include <QMetaObject>

#include <json.h>

namespace {

const char* const kSetDisplayState = "luna://com.webos.surfacemanager/setDisplayState";
const char* const kPrefsSet = "palm://com.palm.preferences/appProperties/setAppProperty";
const char* const kPower = "/com/palm/power";

std::string battery(int percent)
{
    return "{\"percent\":" + std::to_string(percent) + ",\"percent_ui\":" + std::to_string(percent)
         + ",\"temperature_C\":25,\"current_mA\":-300,\"avg_current_mA\":-280,\"voltage_mV\":3900,"
           "\"capacity_mAh\":1500.000000,\"capacity_full_mAh\":3000.000000,"
           "\"capacity_design_mAh\":3000.000000,\"health\":\"good\"}";
}

// batteryd's chargerStatus, as in test_power.cpp.
const char* const kUsbConnected =
    "{\"type\":\"usb\",\"name\":\"usb\",\"connected\":true,\"current_mA\":500,\"message_source\":\"batteryd\"}";

// What the socket notifier does when the keys device has events.
void powerKey()
{
    fakehw::queueKey(NYX_KEYS_CUSTOM_KEY_POWER_ON, NYX_KEY_TYPE_CUSTOM, true);
    fakehw::queueKey(NYX_KEYS_CUSTOM_KEY_POWER_ON, NYX_KEY_TYPE_CUSTOM, false);
    InputEventMonitor monitor;
    ASSERT_TRUE(QMetaObject::invokeMethod(&monitor, "readKeyboardData", Qt::DirectConnection));
}

int boolField(const std::string& reply, const char* key)
{
    json_object* o = json_tokener_parse(reply.c_str());
    if (!o)
        return -1;
    json_object* v = nullptr;
    int out = json_object_object_get_ex(o, key, &v) ? json_object_get_boolean(v) : -1;
    json_object_put(o);
    return out;
}

int intField(const std::string& reply, const char* key)
{
    json_object* o = json_tokener_parse(reply.c_str());
    if (!o)
        return -1;
    json_object* v = nullptr;
    int out = json_object_object_get_ex(o, key, &v) ? json_object_get_int(v) : -1;
    json_object_put(o);
    return out;
}

} // namespace

class GlanceTest : public DisplayManagerTest {
protected:
    void setUpHost() override
    {
        FakeProximity::created = 0;
        FakeProximity::starts = 0;
        FakeProximity::refuse = false;
        FakeProximity::onStart = 0;
        QSensorManager::registerBackend(QProximitySensor::sensorType, kProximityId, &factory);
        QSensorManager::setDefaultBackend(QProximitySensor::sensorType, kProximityId);
        if (glanceStored())
            fakehw::setAppPref("glance", "{\"glance\":true}");
    }

    void TearDown() override
    {
        DisplayManagerTest::TearDown();
        QSensorManager::unregisterBackend(QProximitySensor::sensorType, kProximityId);
    }

    // Supported, on, and the display gone off with the glance up and the
    // compositor done with it; the records cleared.
    void glanceUp()
    {
        Peer::setGlanceSupported(dm, true);
        displayOnFirst();
        setState("off");
        ASSERT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
        ASSERT_TRUE(Peer::glanceShown(dm));
        compositorReplies("{\"returnValue\":true}");
        fakebus::clearRecords();
    }

    // The glance has gone: the panel asked to power off, the shell told.
    void expectGlanceDown()
    {
        EXPECT_FALSE(Peer::glanceShown(dm));
        EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
        auto off = displayOffPosts();
        ASSERT_EQ(1u, off.size());
        EXPECT_EQ(0, boolField(off[0], "glance"));
        compositorReplies("{\"returnValue\":true}");
        fakebus::clearRecords();
    }

    void expectGlanceBack()
    {
        EXPECT_TRUE(Peer::glanceShown(dm));
        EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
        auto off = displayOffPosts();
        ASSERT_EQ(1u, off.size());
        EXPECT_EQ(1, boolField(off[0], "glance"));
    }

    // The glanceTick events posted on the public status since the records
    // were cleared: the shell subscribes there.
    size_t glanceTickPosts()
    {
        size_t n = 0;
        for (const auto& p : fakebus::posts())
            if (p.category == "/" && p.method == "status"
                    && p.payload == "{\"returnValue\":true,\"event\":\"glanceTick\"}")
                n++;
        return n;
    }

    // The setting as the daemon finds it stored at start-up.
    virtual bool glanceStored() const { return true; }

    // What the daemon last asked the compositor for, or "" for nothing.
    std::string lastPanelRequest()
    {
        auto calls = fakebus::callsTo(kSetDisplayState);
        return calls.empty() ? std::string() : calls.back().payload;
    }

    // The compositor answers the last request.
    void compositorReplies(const std::string& payload)
    {
        auto calls = fakebus::callsTo(kSetDisplayState);
        ASSERT_FALSE(calls.empty());
        fakebus::reply(calls.back().token, payload);
    }

    void setState(const char* state)
    {
        call("/control", "setState", std::string("{\"state\":\"") + state + "\"}");
    }

    // The display on, the compositor done with it, the records cleared.
    void displayOnFirst()
    {
        setState("on");
        compositorReplies("{\"returnValue\":true}");
        fakebus::clearRecords();
    }

    // The displayOff events posted since the records were cleared.
    std::vector<std::string> displayOffPosts()
    {
        std::vector<std::string> out;
        for (const auto& p : fakebus::posts())
            if (p.category == "/control" && p.method == "status"
                    && p.payload.find("\"displayOff\"") != std::string::npos)
                out.push_back(p.payload);
        return out;
    }

    int property(const char* name)
    {
        auto r = call("/control", "getProperty", std::string("{\"properties\":[\"") + name + "\"]}");
        if (r.replies.empty())
            return -1;
        return boolField(r.replies.back(), name);
    }
};

class GlanceNotStoredTest : public GlanceTest {
protected:
    bool glanceStored() const override { return false; }
};

// No [Display] LowPowerDisplay on the build host: the panel has no mode to
// glance in, so the setting is refused and a stored one does nothing.
TEST_F(GlanceTest, NotSupportedWithoutTheMachineSaying)
{
    EXPECT_EQ(0, property("glanceSupported"));

    auto r = call("/control", "setProperty", "{\"glance\":true}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(0, boolField(r.replies.back(), "returnValue"));
    EXPECT_EQ(59, intField(r.replies.back(), "errorCode"));

    displayOnFirst();
    setState("off");
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    auto off = displayOffPosts();
    ASSERT_EQ(1u, off.size());
    EXPECT_EQ(0, boolField(off[0], "glance"));
}

TEST_F(GlanceTest, DisplayOffDozesWithTheGlanceUp)
{
    Peer::setGlanceSupported(dm, true);
    EXPECT_EQ(1, property("glanceSupported"));
    EXPECT_EQ(1, property("glance"));

    displayOnFirst();
    setState("off");

    EXPECT_EQ(DisplayStateOff, Peer::state(dm));
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_TRUE(Peer::glanceShown(dm));
    // Off as far as the rest of the daemon goes.
    EXPECT_FALSE(Peer::backlightOn(dm));

    auto off = displayOffPosts();
    ASSERT_EQ(1u, off.size());
    EXPECT_EQ(1, boolField(off[0], "glance"));

    auto status = call("/control", "status", "{}");
    ASSERT_FALSE(status.replies.empty());
    EXPECT_EQ(1, boolField(status.replies.back(), "glance"));

    // The panel dozing lets the system suspend, as a dark one does.
    compositorReplies("{\"returnValue\":true,\"state\":\"doze\"}");
    EXPECT_TRUE(Peer::allowSuspend(dm));
}

TEST_F(GlanceTest, DisplayOnLeavesTheGlance)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    setState("on");
    EXPECT_EQ("{\"state\":\"on\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceShown(dm));
    auto status = call("/control", "status", "{}");
    ASSERT_FALSE(status.replies.empty());
    EXPECT_EQ(0, boolField(status.replies.back(), "glance"));
}

TEST_F(GlanceNotStoredTest, SettingOffMeansADarkPanel)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceShown(dm));
}

// A hwcomposer without DOZE_SUSPEND: the compositor says so, and from then on
// there is no glance - this time and later.
TEST_F(GlanceTest, CompositorWithoutTheModeTakesTheGlanceAway)
{
    Peer::setGlanceSupported(dm, true);
    auto sub = call("/control", "getProperty", "{\"properties\":[\"glanceSupported\"],\"subscribe\":true}", true);
    displayOnFirst();
    setState("off");
    ASSERT_EQ("{\"state\":\"doze\"}", lastPanelRequest());

    compositorReplies("{\"returnValue\":false,\"errorCode\":109,\"errorText\":\"ERR_UNSUPPORTED_STATE\"}");

    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceShown(dm));
    EXPECT_EQ(0, property("glanceSupported"));

    // The shell hears that the display is plainly off after all.
    auto off = displayOffPosts();
    ASSERT_EQ(2u, off.size());
    EXPECT_EQ(1, boolField(off[0], "glance"));
    EXPECT_EQ(0, boolField(off[1], "glance"));

    // And the subscriber to glanceSupported hears it went.
    bool told = false;
    for (const auto& p : fakebus::posts())
        if (boolField(p.payload, "glanceSupported") == 0)
            told = true;
    EXPECT_TRUE(told);

    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();
    setState("on");
    compositorReplies("{\"returnValue\":true}");
    setState("off");
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
}

// A compositor older than "doze" knows only "on" and "off" and answers
// ERR_INVALID_STATE, leaving the panel on: that is no glance either.
TEST_F(GlanceTest, CompositorWithoutDozeTakesTheGlanceAway)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    ASSERT_EQ("{\"state\":\"doze\"}", lastPanelRequest());

    compositorReplies("{\"returnValue\":false,\"errorCode\":107,\"errorText\":\"ERR_INVALID_STATE\"}");

    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceShown(dm));
    EXPECT_EQ(0, property("glanceSupported"));
}

// Any other failure (a compositor that is restarting, a timeout) is not a
// verdict on the panel: the glance stays.
TEST_F(GlanceTest, OtherCompositorErrorsKeepTheGlance)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    compositorReplies("{\"returnValue\":false,\"errorCode\":108,\"errorText\":\"ERR_NO_PLATFORM_SCREEN\"}");
    EXPECT_TRUE(Peer::glanceShown(dm));
    EXPECT_EQ(1, property("glanceSupported"));
}

// The display goes off during a call: that is OffOnCall, never the glance.
TEST_F(GlanceTest, NoGlanceDuringACall)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    Peer::setOnCall(dm, true);
    setState("off");
    EXPECT_EQ(DisplayStateOffOnCall, Peer::state(dm));
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceShown(dm));
    Peer::setOnCall(dm, false);
}

TEST_F(GlanceTest, SwitchedOffWhileUpGoesDark)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    auto r = call("/control", "setProperty", "{\"glance\":false}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(1, boolField(r.replies.back(), "returnValue"));
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceShown(dm));
    auto off = displayOffPosts();
    ASSERT_EQ(1u, off.size());
    EXPECT_EQ(0, boolField(off[0], "glance"));
    EXPECT_FALSE(fakebus::callsTo(kPrefsSet).empty());
}

TEST_F(GlanceNotStoredTest, SwitchedOnWhileOffComesUp)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    auto r = call("/control", "setProperty", "{\"glance\":true}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(1, boolField(r.replies.back(), "returnValue"));
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_TRUE(Peer::glanceShown(dm));
    EXPECT_EQ(1, property("glance"));
    auto calls = fakebus::callsTo(kPrefsSet);
    ASSERT_FALSE(calls.empty());
    EXPECT_NE(std::string::npos, calls.back().payload.find("\"glance\":true"));
}

TEST_F(GlanceTest, SettingMustBeABoolean)
{
    Peer::setGlanceSupported(dm, true);
    auto r = call("/control", "setProperty", "{\"glance\":1}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(0, boolField(r.replies.back(), "returnValue"));
    EXPECT_EQ(1, property("glance"));
}

/* ---- what takes the glance down ------------------------------------------ */

// Pocket or face down: the panel powers off, and the glance is back once the
// sensor clears.
TEST_F(GlanceTest, CoveredProximityTakesTheGlanceDownUntilItClears)
{
    glanceUp();
    ASSERT_NE(FakeProximity::current, nullptr);
    EXPECT_TRUE(FakeProximity::current->running);

    FakeProximity::current->publish(true);
    expectGlanceDown();
    EXPECT_EQ(DisplayStateOff, Peer::state(dm));

    FakeProximity::current->publish(false);
    expectGlanceBack();
}

// The glance watches the sensor without tap to wake, and the display on
// stops it.
TEST_F(GlanceTest, ProximityIsWatchedForTheGlanceAlone)
{
    call("/control", "setProperty", "{\"tapToWake\":false}");
    glanceUp();
    ASSERT_NE(FakeProximity::current, nullptr);
    EXPECT_TRUE(FakeProximity::current->running);

    setState("on");
    EXPECT_FALSE(FakeProximity::current->running);
}

TEST_F(GlanceTest, TimeoutTakesTheGlanceDownUntilTheDisplayIsOn)
{
    EXPECT_EQ(600, intField(call("/control", "getProperty", "{\"properties\":[\"glanceTimeout\"]}").replies.back(), "glanceTimeout"));
    glanceUp();
    EXPECT_TRUE(Peer::glanceTimerRunning(dm));

    Peer::fireGlanceTimer(dm);
    expectGlanceDown();

    // A clear sensor does not bring it back: it timed out.
    FakeProximity::current->publish(false);
    EXPECT_FALSE(Peer::glanceShown(dm));
    EXPECT_TRUE(displayOffPosts().empty());

    // The next time the display goes off, the glance is up again.
    setState("on");
    EXPECT_FALSE(Peer::glanceTimerRunning(dm));
    compositorReplies("{\"returnValue\":true}");
    setState("off");
    EXPECT_TRUE(Peer::glanceShown(dm));
    EXPECT_TRUE(Peer::glanceTimerRunning(dm));
}

// The timeout comes from the kernel, through the timerfd and the main loop.
TEST_F(GlanceTest, TimeoutComesThroughTheAlarmTimer)
{
    glanceUp();
    ASSERT_TRUE(Peer::glanceTimerRunning(dm));
    ASSERT_TRUE(Peer::armGlanceAlarmMs(dm, 20));

    const gint64 until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    while (Peer::glanceShown(dm) && g_get_monotonic_time() < until)
        g_main_context_iteration(NULL, FALSE);

    EXPECT_FALSE(Peer::glanceTimerRunning(dm));
    expectGlanceDown();
}

// The display on before the timeout: it is cleared, and does not fire later.
TEST_F(GlanceTest, DisplayOnClearsTheTimeout)
{
    glanceUp();
    ASSERT_TRUE(Peer::armGlanceAlarmMs(dm, 20));
    setState("on");
    compositorReplies("{\"returnValue\":true}");
    EXPECT_FALSE(Peer::glanceTimerRunning(dm));

    const gint64 until = g_get_monotonic_time() + 100 * 1000;
    while (g_get_monotonic_time() < until)
        g_main_context_iteration(NULL, FALSE);

    fakebus::clearRecords();
    setState("off");
    EXPECT_TRUE(Peer::glanceShown(dm));
}

TEST_F(GlanceTest, TimeoutZeroMeansNoTimeout)
{
    auto r = call("/control", "setProperty", "{\"glanceTimeout\":0}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(1, boolField(r.replies.back(), "returnValue"));
    auto calls = fakebus::callsTo(kPrefsSet);
    ASSERT_FALSE(calls.empty());
    EXPECT_NE(std::string::npos, calls.back().payload.find("\"glanceTimeout\":0"));

    glanceUp();
    EXPECT_FALSE(Peer::glanceTimerRunning(dm));
}

TEST_F(GlanceTest, TimeoutMustBeSecondsZeroOrMore)
{
    for (const char* bad : {"{\"glanceTimeout\":-1}", "{\"glanceTimeout\":\"10\"}", "{\"glanceTimeout\":true}"}) {
        auto r = call("/control", "setProperty", bad);
        ASSERT_FALSE(r.replies.empty()) << bad;
        EXPECT_EQ(0, boolField(r.replies.back(), "returnValue")) << bad;
        EXPECT_EQ(61, intField(r.replies.back(), "errorCode")) << bad;
    }
    EXPECT_EQ(600, intField(call("/control", "getProperty", "{\"properties\":[\"glanceTimeout\"]}").replies.back(), "glanceTimeout"));
}

// The power key with the glance up powers the panel down; it does not light
// the display. The next press does.
TEST_F(GlanceTest, PowerKeyTakesTheGlanceDownAndTheNextPressLights)
{
    glanceUp();

    powerKey();
    EXPECT_EQ(DisplayStateOff, Peer::state(dm));
    expectGlanceDown();

    powerKey();
    EXPECT_NE(DisplayStateOff, Peer::state(dm));
    EXPECT_EQ("{\"state\":\"on\"}", lastPanelRequest());
}

// Without the glance up, the power key lights an off display as ever.
TEST_F(GlanceNotStoredTest, PowerKeyLightsADarkDisplay)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    powerKey();
    EXPECT_NE(DisplayStateOff, Peer::state(dm));
}

TEST_F(GlanceTest, LowBatteryTakesTheGlanceDownAndAChargerBringsItBack)
{
    glanceUp();

    fakebus::emitSignal(kPower, "batteryStatus", battery(15));
    EXPECT_TRUE(Peer::glanceShown(dm));
    EXPECT_TRUE(displayOffPosts().empty());

    fakebus::emitSignal(kPower, "batteryStatus", battery(14));
    expectGlanceDown();

    // A display that goes off on a low battery is plainly off.
    setState("on");
    compositorReplies("{\"returnValue\":true}");
    setState("off");
    EXPECT_FALSE(Peer::glanceShown(dm));
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    // On a charger it may glance at any level.
    fakebus::emitSignal(kPower, "chargerStatus", kUsbConnected);
    ASSERT_NE(CHARGER_NONE, Peer::charger(dm));
    if (!fakebus::callsTo(kSetDisplayState).empty())
        compositorReplies("{\"returnValue\":true}");
    setState("on");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();
    setState("off");
    EXPECT_TRUE(Peer::glanceShown(dm));
}

TEST_F(GlanceTest, NoBatteryLimitWhenTheMachineSetsNone)
{
    Peer::setGlanceMinBattery(dm, 0);
    glanceUp();
    fakebus::emitSignal(kPower, "batteryStatus", battery(1));
    EXPECT_TRUE(Peer::glanceShown(dm));
}

/* ---- the glance's clock ------------------------------------------------ */

// With the glance up, the next minute is set on the clock: due within the
// minute, never later.
TEST_F(GlanceTest, GlanceUpSetsTheClockForTheNextMinute)
{
    glanceUp();
    EXPECT_TRUE(Peer::glanceTickArmed(dm));
    const long dueIn = Peer::glanceTickDueIn(dm);
    EXPECT_GT(dueIn, 0);
    EXPECT_LE(dueIn, 60);
}

// A tick tells the shell, holds off suspend for it to draw, and sets the
// next one.
TEST_F(GlanceTest, TickTellsTheShellAndWaitsForItToDraw)
{
    glanceUp();
    ASSERT_TRUE(Peer::allowSuspend(dm));

    Peer::fireGlanceTick(dm);

    EXPECT_EQ(1u, glanceTickPosts());
    EXPECT_TRUE(Peer::glanceTickAwake(dm));
    EXPECT_FALSE(Peer::allowSuspend(dm));
    EXPECT_TRUE(Peer::glanceTickArmed(dm));

    Peer::endGlanceTickAwake(dm);
    EXPECT_TRUE(Peer::allowSuspend(dm));
}

TEST_F(GlanceTest, TickComesThroughTheAlarmTimer)
{
    glanceUp();
    ASSERT_TRUE(Peer::armGlanceTickMs(dm, 20));

    const gint64 until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    while (glanceTickPosts() == 0 && g_get_monotonic_time() < until)
        g_main_context_iteration(NULL, FALSE);

    EXPECT_EQ(1u, glanceTickPosts());
    EXPECT_TRUE(Peer::glanceTickArmed(dm));
}

// No glance, no clock: the display on, or the glance taken down with the
// display still off, stops it and lets the system suspend.
TEST_F(GlanceTest, DisplayOnStopsTheClock)
{
    glanceUp();
    Peer::fireGlanceTick(dm);
    ASSERT_TRUE(Peer::glanceTickAwake(dm));

    setState("on");
    compositorReplies("{\"returnValue\":true}");

    EXPECT_FALSE(Peer::glanceTickArmed(dm));
    EXPECT_FALSE(Peer::glanceTickAwake(dm));
    EXPECT_EQ(0, Peer::glanceTickDueIn(dm));   // the kernel's timer cleared too
}

TEST_F(GlanceTest, GlanceDownStopsTheClock)
{
    glanceUp();
    Peer::fireGlanceTimer(dm);
    expectGlanceDown();

    EXPECT_FALSE(Peer::glanceTickArmed(dm));
    EXPECT_TRUE(Peer::allowSuspend(dm));

    // A tick already on its way is dropped.
    Peer::fireGlanceTick(dm);
    EXPECT_EQ(0u, glanceTickPosts());
}

TEST_F(GlanceNotStoredTest, NoClockWithoutTheGlance)
{
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    EXPECT_FALSE(Peer::glanceTickArmed(dm));
}

// A machine whose panel stays lit coming back from doze-suspend has the
// glance there: [Display] GlanceDozeSuspend.
TEST_F(GlanceTest, MachineCanHaveTheGlanceInDozeSuspend)
{
    Peer::setGlanceDozeSuspend(dm, true);
    Peer::setGlanceSupported(dm, true);
    displayOnFirst();
    setState("off");
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
    EXPECT_TRUE(Peer::glanceShown(dm));
}

// The glance's first frame. A shell that confirms its draws (a glanceDrawn
// subscription) gets the glance onto the still lit panel before the panel is
// dimmed and put in its low-power mode: done at once, the panel holds the
// screen it showed before, dimmed, until the glance replaces it.
class GlanceDrawTest : public GlanceTest {
protected:
    void SetUp() override
    {
        GlanceTest::SetUp();
        Peer::setGlanceSupported(dm, true);
        auto r = call("/control", "glanceDrawn", "{\"subscribe\":true}", true, kShell);
        ASSERT_FALSE(r.replies.empty());
        EXPECT_EQ(1, boolField(r.replies.back(), "subscribed"));
        ASSERT_EQ(1, Peer::glanceDrawers(dm));
        displayOnFirst();
    }

    void shellDrew() { call("/control", "glanceDrawn", "{}", false, kShell); }

    static constexpr const char* kShell = "com.webos.surfacemanager";
};

TEST_F(GlanceDrawTest, PanelWaitsForTheShellToDraw)
{
    setState("off");

    // The shell is told, the panel left as it is.
    auto off = displayOffPosts();
    ASSERT_EQ(1u, off.size());
    EXPECT_EQ(1, boolField(off[0], "glance"));
    EXPECT_EQ("", lastPanelRequest());
    EXPECT_TRUE(Peer::backlightOn(dm));
    EXPECT_TRUE(Peer::glanceDrawWaiting(dm));
    EXPECT_FALSE(Peer::allowSuspend(dm));

    shellDrew();
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::backlightOn(dm));
    EXPECT_FALSE(Peer::glanceDrawWaiting(dm));
    compositorReplies("{\"returnValue\":true}");
    EXPECT_TRUE(Peer::allowSuspend(dm));
}

TEST_F(GlanceDrawTest, WaitRunsOut)
{
    setState("off");
    EXPECT_EQ("", lastPanelRequest());

    Peer::fireGlanceDrawTimer(dm);
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_TRUE(Peer::glanceShown(dm));

    // A confirmation after that changes nothing.
    fakebus::clearRecords();
    shellDrew();
    EXPECT_EQ("", lastPanelRequest());
}

TEST_F(GlanceDrawTest, ShellGoneEndsTheWait)
{
    setState("off");
    EXPECT_EQ("", lastPanelRequest());

    EXPECT_EQ(1, fakebus::dropSubscriber(kShell));
    EXPECT_EQ(0, Peer::glanceDrawers(dm));
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceDrawWaiting(dm));

    // And the next display off does not wait at all.
    compositorReplies("{\"returnValue\":true}");
    displayOnFirst();
    setState("off");
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
}

TEST_F(GlanceDrawTest, DisplayOnDuringTheWait)
{
    setState("off");
    setState("on");
    EXPECT_FALSE(Peer::glanceDrawWaiting(dm));
    EXPECT_TRUE(Peer::backlightOn(dm));

    // The panel was never put to doze; a late confirmation does not either.
    shellDrew();
    for (const auto& c : fakebus::callsTo(kSetDisplayState))
        EXPECT_NE("{\"state\":\"doze\"}", c.payload);
}

TEST_F(GlanceDrawTest, EveryDisplayOffWaitsAgain)
{
    setState("off");
    shellDrew();
    compositorReplies("{\"returnValue\":true}");
    displayOnFirst();

    setState("off");
    EXPECT_EQ("", lastPanelRequest());
    EXPECT_TRUE(Peer::glanceDrawWaiting(dm));
    shellDrew();
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
}

TEST_F(GlanceDrawTest, NoWaitWithoutTheGlance)
{
    setState("off");
    shellDrew();
    compositorReplies("{\"returnValue\":true}");
    displayOnFirst();

    call("/control", "setProperty", "{\"glance\":false}");
    fakebus::clearRecords();
    setState("off");
    EXPECT_EQ("{\"state\":\"off\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceDrawWaiting(dm));
}

// Coming up on a dark panel there is nothing to wait for: the compositor
// draws nothing while the panel is off.
TEST_F(GlanceDrawTest, NoWaitOnADarkPanel)
{
    call("/control", "setProperty", "{\"glance\":false}");
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    call("/control", "setProperty", "{\"glance\":true}");
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceDrawWaiting(dm));
}

// The glance's face. The shell draws the glance's black first, says so with
// {"face": false}, and draws its face once the panel is in a doze mode,
// {"face": true}. Where the machine wants "dozeSuspend", the panel holds
// "doze" until the face is drawn: a frame in doze-suspend takes the panel
// to doze and back, which shows.
class GlanceFaceTest : public GlanceDrawTest {
protected:
    void SetUp() override
    {
        GlanceDrawTest::SetUp();
        Peer::setGlanceDozeSuspend(dm, true);
    }

    void shellDrewBlack() { call("/control", "glanceDrawn", "{\"face\":false}", false, kShell); }
    void shellDrewFace() { call("/control", "glanceDrawn", "{\"face\":true}", false, kShell); }
};

TEST_F(GlanceFaceTest, DozeHeldUntilTheFaceIsDrawn)
{
    setState("off");
    EXPECT_EQ("", lastPanelRequest());

    shellDrewBlack();
    EXPECT_FALSE(Peer::backlightOn(dm));
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceFaceWaiting(dm));
    compositorReplies("{\"returnValue\":true}");
    EXPECT_TRUE(Peer::glanceFaceWaiting(dm));

    shellDrewFace();
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceFaceWaiting(dm));
    compositorReplies("{\"returnValue\":true}");
    EXPECT_TRUE(Peer::allowSuspend(dm));
    EXPECT_EQ(2u, fakebus::callsTo(kSetDisplayState).size());
}

TEST_F(GlanceFaceTest, FaceWaitRunsOut)
{
    setState("off");
    shellDrewBlack();
    compositorReplies("{\"returnValue\":true}");
    ASSERT_TRUE(Peer::glanceFaceWaiting(dm));

    Peer::fireGlanceFaceTimer(dm);
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
}

// A shell that confirms once, without "face", has drawn the whole glance.
TEST_F(GlanceFaceTest, WholeGlanceGoesStraightToDozeSuspend)
{
    setState("off");
    shellDrew();
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
    compositorReplies("{\"returnValue\":true}");
    EXPECT_FALSE(Peer::glanceFaceWaiting(dm));
}

// The face drawn before the compositor answered the "doze": on with the
// reply.
TEST_F(GlanceFaceTest, FaceBeforeTheCompositorAnswers)
{
    setState("off");
    shellDrewBlack();
    ASSERT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    shellDrewFace();
    EXPECT_EQ(1u, fakebus::callsTo(kSetDisplayState).size());

    compositorReplies("{\"returnValue\":true}");
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceFaceWaiting(dm));
}

// The face drawn, and the compositor never answering the "doze": on once
// the face wait runs out.
TEST_F(GlanceFaceTest, FaceDrawnCompositorSilent)
{
    setState("off");
    shellDrewBlack();
    ASSERT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    shellDrewFace();
    Peer::fireCompositorTimer(dm);
    EXPECT_EQ(1u, fakebus::callsTo(kSetDisplayState).size());
    ASSERT_TRUE(Peer::glanceFaceWaiting(dm));

    Peer::fireGlanceFaceTimer(dm);
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
}

TEST_F(GlanceFaceTest, DisplayOnEndsTheFaceWait)
{
    setState("off");
    shellDrewBlack();
    compositorReplies("{\"returnValue\":true}");
    ASSERT_TRUE(Peer::glanceFaceWaiting(dm));

    setState("on");
    EXPECT_FALSE(Peer::glanceFaceWaiting(dm));
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();
    shellDrewFace();
    EXPECT_EQ("", lastPanelRequest());
}

TEST_F(GlanceFaceTest, ShellGoneEndsTheFaceWait)
{
    setState("off");
    shellDrewBlack();
    compositorReplies("{\"returnValue\":true}");
    ASSERT_TRUE(Peer::glanceFaceWaiting(dm));

    EXPECT_EQ(1, fakebus::dropSubscriber(kShell));
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
    EXPECT_FALSE(Peer::glanceFaceWaiting(dm));
}

// Up on a dark panel there is no first frame to wait for, but the face is
// still drawn in "doze".
TEST_F(GlanceFaceTest, DarkPanelHoldsDozeForTheFace)
{
    call("/control", "setProperty", "{\"glance\":false}");
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    call("/control", "setProperty", "{\"glance\":true}");
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    compositorReplies("{\"returnValue\":true}");

    shellDrewBlack();
    EXPECT_EQ(1u, fakebus::callsTo(kSetDisplayState).size());
    shellDrewFace();
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
}

// The same, with only the face confirmed.
TEST_F(GlanceFaceTest, DarkPanelFaceAlone)
{
    call("/control", "setProperty", "{\"glance\":false}");
    setState("off");
    compositorReplies("{\"returnValue\":true}");
    fakebus::clearRecords();

    call("/control", "setProperty", "{\"glance\":true}");
    compositorReplies("{\"returnValue\":true}");
    shellDrewFace();
    EXPECT_EQ("{\"state\":\"dozeSuspend\"}", lastPanelRequest());
}

TEST_F(GlanceFaceTest, FaceMustBeABoolean)
{
    auto r = call("/control", "glanceDrawn", "{\"face\":\"yes\"}", false, kShell);
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(0, boolField(r.replies.back(), "returnValue"));
}

TEST_F(GlanceFaceTest, EveryDisplayOffHoldsDozeAgain)
{
    setState("off");
    shellDrewBlack();
    compositorReplies("{\"returnValue\":true}");
    shellDrewFace();
    compositorReplies("{\"returnValue\":true}");
    displayOnFirst();

    setState("off");
    shellDrewBlack();
    EXPECT_EQ("{\"state\":\"doze\"}", lastPanelRequest());
    compositorReplies("{\"returnValue\":true}");
    EXPECT_TRUE(Peer::glanceFaceWaiting(dm));
}
