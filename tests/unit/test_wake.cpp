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
 * Double tap to wake.
 *
 * The touch panel detects the gesture itself while the display is off. The
 * daemon's part: arm it through nyx (the wake gesture bit of the touchpanel
 * mode) when the tapToWake property is on, say whether the device has it
 * (tapToWakeSupported: the module took the mode), and when the gesture comes
 * in - a touchpanel event whose item has gestureKey KEY_WAKEUP - light an off
 * display unless the proximity sensor says the panel is covered.
 *
 * The proximity sensor is stood in for by a Qt Sensors backend registered
 * here, as sensorfw's is on a device.
 */

#include "fixture.h"
#include "InputEventMonitor.h"

#include <QMetaObject>
#include <QProximitySensor>
#include <QtSensors/qsensorbackend.h>
#include <QtSensors/qsensormanager.h>

#include <json.h>

namespace {

const char kProximityId[] = "test.proximity";
const char* const kPrefsSet = "palm://com.palm.preferences/appProperties/setAppProperty";
const char* const kResume = "luna://com.webos.service.sleep/com/palm/power/resume";

class FakeProximity : public QSensorBackend {
public:
    explicit FakeProximity(QSensor* sensor) : QSensorBackend(sensor)
    {
        setReading<QProximityReading>(&m_reading);
        addDataRate(1, 100);
        current = this;
        created++;
    }
    ~FakeProximity() override
    {
        if (current == this)
            current = nullptr;
    }
    void start() override
    {
        // A device with no proximity sensor: the backend cannot start.
        if (refuse) {
            sensorStopped();
            return;
        }
        running = true;
        starts++;
        // sensorfw hands over the value it has while the sensor starts,
        // before start() returns.
        if (onStart != 0)
            publish(onStart > 0);
    }
    void stop() override { running = false; }

    void publish(bool covered)
    {
        m_reading.setClose(covered);
        m_reading.setTimestamp(++m_timestamp);
        newReadingAvailable();
    }

    bool running = false;
    static FakeProximity* current;
    static int created;
    static int starts;
    static bool refuse;
    static int onStart;   // reading given inside start(): 0 none, 1 covered, -1 clear

private:
    QProximityReading m_reading;
    quint64 m_timestamp = 0;
};

FakeProximity* FakeProximity::current = nullptr;
int FakeProximity::created = 0;
int FakeProximity::starts = 0;
bool FakeProximity::refuse = false;
int FakeProximity::onStart = 0;

class FakeProximityFactory : public QSensorBackendFactory {
public:
    QSensorBackend* createBackend(QSensor* sensor) override { return new FakeProximity(sensor); }
};

FakeProximityFactory factory;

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

bool lit(DisplayState s)
{
    return s == DisplayStateOn || s == DisplayStateOnLocked
        || s == DisplayStateOnPuck || s == DisplayStateDockMode;
}

bool wakeBit(int32_t mode)
{
    return mode >= 0 && (mode & NYX_TOUCHPANEL_MODE_WAKE_GESTURE) != 0;
}

} // namespace

class WakeGestureTest : public DisplayManagerTest {
protected:
    void setUpHost() override
    {
        FakeProximity::created = 0;
        FakeProximity::starts = 0;
        FakeProximity::refuse = false;
        FakeProximity::onStart = 0;
        QSensorManager::registerBackend(QProximitySensor::sensorType, kProximityId, &factory);
        QSensorManager::setDefaultBackend(QProximitySensor::sensorType, kProximityId);
        if (tapToWakeStored())
            fakehw::setAppPref("tapToWake", "{\"tapToWake\":true}");
        fakehw::setTouchpanelModeResult(modeResult());
    }

    void TearDown() override
    {
        DisplayManagerTest::TearDown();
        QSensorManager::unregisterBackend(QProximitySensor::sensorType, kProximityId);
    }

    // The setting as the daemon finds it stored at start-up.
    virtual bool tapToWakeStored() const { return true; }
    // What the device's touchpanel module makes of the mode.
    virtual nyx_error_t modeResult() const { return NYX_ERROR_NONE; }

    // The compositor confirms the panel power state it was last asked for.
    void compositorDone()
    {
        auto calls = fakebus::callsTo("luna://com.webos.surfacemanager/setDisplayState");
        if (!calls.empty())
            fakebus::reply(calls.back().token, "{\"returnValue\":true}");
        fakebus::clearRecords();
    }

    void setState(const char* state)
    {
        std::string payload = std::string("{\"state\":\"") + state + "\"}";
        call("/control", "setState", payload);
        compositorDone();
    }

    // A display that was on and has gone off, backlight and panel with it.
    void displayOff()
    {
        setState("on");
        ASSERT_TRUE(lit(Peer::state(dm)));
        setState("off");
        ASSERT_EQ(Peer::state(dm), DisplayStateOff);
        ASSERT_FALSE(Peer::backlightOn(dm));
    }

    // What the socket notifier does when the touchpanel has events.
    void deliverTouches()
    {
        InputEventMonitor monitor;
        ASSERT_TRUE(QMetaObject::invokeMethod(&monitor, "readTouchpanelData", Qt::DirectConnection));
        EXPECT_EQ(fakehw::queuedTouches(), 0u);
    }

    void doubleTap()
    {
        fakehw::queueWakeGesture();
        deliverTouches();
    }

    int property(const char* name)
    {
        auto r = call("/control", "getProperty", std::string("{\"properties\":[\"") + name + "\"]}");
        return r.replies.empty() ? -1 : boolField(r.replies[0], name);
    }
};

class WakeGestureSettingOffTest : public WakeGestureTest {
protected:
    bool tapToWakeStored() const override { return false; }
};

class NoWakeGestureTest : public WakeGestureTest {
protected:
    nyx_error_t modeResult() const override { return NYX_ERROR_NOT_IMPLEMENTED; }
};

/* ---- the setting -------------------------------------------------------- */

// The stored setting is known at start, but the panel is only told when the
// display next goes off: a driver must not have its switch changed while the
// panel sleeps, and at start nobody knows whether it does.
TEST_F(WakeGestureTest, StoredSettingReachesThePanelWhenTheDisplayGoesOff)
{
    EXPECT_FALSE(wakeBit(fakehw::touchpanelMode()));
    EXPECT_EQ(1, property("tapToWake"));
    EXPECT_EQ(1, property("tapToWakeSupported"));

    displayOff();
    EXPECT_TRUE(wakeBit(fakehw::touchpanelMode()));
}

// Off is the default, and it is written too: a driver that boots with the
// gesture armed is disarmed when the display first goes off.
TEST_F(WakeGestureSettingOffTest, PanelIsDisarmedWhenTheDisplayGoesOff)
{
    EXPECT_EQ(0, property("tapToWake"));
    EXPECT_EQ(1, property("tapToWakeSupported"));

    setState("on");
    const int before = fakehw::touchpanelModeWrites();
    setState("off");
    EXPECT_GT(fakehw::touchpanelModeWrites(), before);
    EXPECT_GE(fakehw::touchpanelMode(), 0);
    EXPECT_FALSE(wakeBit(fakehw::touchpanelMode()));
}

// With the display off the panel sleeps: the setting changes, the panel hears
// of it only at the end of the next time the display is on.
TEST_F(WakeGestureTest, SettingChangedWithTheDisplayOffWaitsForTheNextDisplayOff)
{
    displayOff();
    ASSERT_TRUE(wakeBit(fakehw::touchpanelMode()));
    const int before = fakehw::touchpanelModeWrites();

    auto r = call("/control", "setProperty", "{\"tapToWake\":false}");
    EXPECT_EQ(1, boolField(r.replies[0], "returnValue"));
    EXPECT_EQ(0, property("tapToWake"));
    EXPECT_EQ(fakehw::touchpanelModeWrites(), before);
    EXPECT_TRUE(wakeBit(fakehw::touchpanelMode()));

    // what a driver that is still armed reports is ignored meanwhile
    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);

    setState("on");
    EXPECT_TRUE(wakeBit(fakehw::touchpanelMode()));
    setState("off");
    EXPECT_FALSE(wakeBit(fakehw::touchpanelMode()));
}

TEST_F(WakeGestureSettingOffTest, SetPropertyArmsStoresAndTellsSubscribers)
{
    setState("on");
    ASSERT_TRUE(lit(Peer::state(dm)));
    auto s = call("/control", "getProperty", "{\"properties\":[\"tapToWake\"],\"subscribe\":true}", true);
    ASSERT_TRUE(s.subscribed);
    fakebus::clearRecords();

    auto r = call("/control", "setProperty", "{\"tapToWake\":true}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(1, boolField(r.replies[0], "returnValue"));

    EXPECT_TRUE(wakeBit(fakehw::touchpanelMode()));
    EXPECT_EQ(1, property("tapToWake"));

    auto stored = fakebus::callsTo(kPrefsSet);
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_EQ(stored[0].payload,
              "{\"appId\":\"com.palm.display\",\"key\":\"tapToWake\",\"value\":{\"tapToWake\":true}}");

    int told = 0;
    for (const auto& p : fakebus::posts())
        if (boolField(p.payload, "tapToWake") == 1)
            told++;
    EXPECT_EQ(told, 1);

    r = call("/control", "setProperty", "{\"tapToWake\":false}");
    EXPECT_EQ(1, boolField(r.replies[0], "returnValue"));
    EXPECT_FALSE(wakeBit(fakehw::touchpanelMode()));
    EXPECT_EQ(0, property("tapToWake"));
}

TEST_F(WakeGestureTest, TapToWakeMustBeABoolean)
{
    for (const char* payload : { "{\"tapToWake\":1}", "{\"tapToWake\":\"true\"}", "{\"tapToWake\":[true]}" }) {
        auto r = call("/control", "setProperty", payload);
        ASSERT_FALSE(r.replies.empty()) << payload;
        EXPECT_EQ(0, boolField(r.replies[0], "returnValue")) << payload;
        EXPECT_EQ(1, property("tapToWake")) << payload;
    }
}

// A device whose touch panel has no wake gesture.
TEST_F(NoWakeGestureTest, NotSupportedAndCannotBeSwitchedOn)
{
    EXPECT_EQ(0, property("tapToWakeSupported"));

    fakebus::clearRecords();
    auto r = call("/control", "setProperty", "{\"tapToWake\":true}");
    ASSERT_FALSE(r.replies.empty());
    EXPECT_EQ(0, boolField(r.replies[0], "returnValue"));
    EXPECT_TRUE(fakebus::callsTo(kPrefsSet).empty());

    // Off can always be asked for.
    r = call("/control", "setProperty", "{\"tapToWake\":false}");
    EXPECT_EQ(1, boolField(r.replies[0], "returnValue"));
}

// Armed again every time the display goes off: a driver may forget it.
TEST_F(WakeGestureTest, PanelIsArmedAgainWhenTheDisplayGoesOff)
{
    setState("on");
    ASSERT_TRUE(lit(Peer::state(dm)));
    const int before = fakehw::touchpanelModeWrites();

    setState("off");
    EXPECT_GT(fakehw::touchpanelModeWrites(), before);
    EXPECT_TRUE(wakeBit(fakehw::touchpanelMode()));
}

/* ---- the gesture -------------------------------------------------------- */

// The proximity sensor listens for as long as the display is off and the
// gesture is armed, and no longer.
TEST_F(WakeGestureTest, TheProximitySensorListensWhileTheDisplayIsOff)
{
    setState("on");
    ASSERT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(Peer::wakeProximityWatching(dm));

    setState("off");
    ASSERT_NE(FakeProximity::current, nullptr);
    EXPECT_TRUE(FakeProximity::current->running);
    EXPECT_TRUE(Peer::wakeProximityWatching(dm));
    EXPECT_EQ(FakeProximity::starts, 1);
    // Listening is not a reason to stay awake.
    EXPECT_TRUE(Peer::allowSuspend(dm));

    setState("on");
    EXPECT_FALSE(FakeProximity::current->running);
    EXPECT_FALSE(Peer::wakeProximityWatching(dm));

    setState("off");
    EXPECT_TRUE(FakeProximity::current->running);
    EXPECT_EQ(FakeProximity::starts, 2);
}

TEST_F(WakeGestureSettingOffTest, TheProximitySensorIsLeftAloneWithTheSettingOff)
{
    displayOff();
    EXPECT_EQ(FakeProximity::created, 0);
}

// No reading since the display went off means nothing is in front of it.
TEST_F(WakeGestureTest, DoubleTapLightsAnOffDisplayAtOnceWhenNothingCoversIt)
{
    displayOff();
    Peer::wakeProximitySettled(dm);

    doubleTap();
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(FakeProximity::current->running);
}

// In a pocket or a bag: the sensor said so when the phone went in.
TEST_F(WakeGestureTest, DoubleTapIsIgnoredWhenThePanelIsCovered)
{
    displayOff();
    Peer::wakeProximitySettled(dm);
    FakeProximity::current->publish(true);

    doubleTap();
    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_TRUE(Peer::allowSuspend(dm));
    // Still listening: it has to hear the phone come out again.
    EXPECT_TRUE(FakeProximity::current->running);

    FakeProximity::current->publish(false);
    doubleTap();
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

// The last reading is the one that counts, however many came before.
TEST_F(WakeGestureTest, TheLastReadingCounts)
{
    displayOff();
    Peer::wakeProximitySettled(dm);
    FakeProximity::current->publish(true);
    FakeProximity::current->publish(false);
    FakeProximity::current->publish(true);

    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);

    FakeProximity::current->publish(false);
    FakeProximity::current->publish(true);
    FakeProximity::current->publish(false);
    doubleTap();
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

// sensorfw hands over the value it last had from inside start(). It is as
// old as the last time anything listened, and a Q25 started in the open
// never corrects it: an old "covered" would keep the display dark for good.
TEST_F(WakeGestureTest, TheValueSensorfwGivesAtTheStartIsNotAReading)
{
    setState("on");
    FakeProximity::onStart = 1;
    setState("off");
    ASSERT_EQ(Peer::state(dm), DisplayStateOff);
    Peer::wakeProximitySettled(dm);

    doubleTap();
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

// What the sensor said while the display was last off is forgotten too.
TEST_F(WakeGestureTest, AnEarlierCoverDoesNotOutliveTheDisplayComingOn)
{
    displayOff();
    Peer::wakeProximitySettled(dm);
    FakeProximity::current->publish(true);

    setState("on");
    setState("off");
    Peer::wakeProximitySettled(dm);

    doubleTap();
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

// A gesture right after the display went off waits for the sensor to have
// had its time: covered, a Titan Pocket and a Nexus 5 say far first and near
// some hundred milliseconds later.
TEST_F(WakeGestureTest, DoubleTapRightAfterDisplayOffWaitsForTheSensor)
{
    displayOff();

    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_TRUE(Peer::wakeGesturePending(dm));
    // The device may not go back to sleep while it waits.
    EXPECT_FALSE(Peer::allowSuspend(dm));

    FakeProximity::current->publish(false);
    EXPECT_TRUE(Peer::wakeGesturePending(dm));
    FakeProximity::current->publish(true);
    Peer::fireWakeProximityTimeout(dm);

    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_TRUE(Peer::allowSuspend(dm));
    EXPECT_TRUE(FakeProximity::current->running);
}

TEST_F(WakeGestureTest, DoubleTapRightAfterDisplayOffLightsItWhenTheSensorStaysSilent)
{
    displayOff();

    doubleTap();
    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_TRUE(Peer::wakeGesturePending(dm));

    Peer::fireWakeProximityTimeout(dm);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
}

// A device with no proximity sensor has nothing to check against.
TEST_F(WakeGestureTest, DoubleTapLightsTheDisplayWithoutAProximitySensor)
{
    setState("on");
    FakeProximity::refuse = true;
    setState("off");
    ASSERT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeProximityWatching(dm));

    doubleTap();
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
}

// The setting off: a driver that reports the gesture anyway is not obeyed.
TEST_F(WakeGestureSettingOffTest, DoubleTapIsIgnored)
{
    displayOff();

    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_EQ(FakeProximity::created, 0);
}

// Switched off while a gesture waits: the answer no longer matters, and the
// sensor is not needed any more.
TEST_F(WakeGestureTest, SwitchingItOffDropsAPendingWake)
{
    displayOff();
    doubleTap();
    ASSERT_TRUE(Peer::wakeGesturePending(dm));

    call("/control", "setProperty", "{\"tapToWake\":false}");
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_FALSE(FakeProximity::current->running);

    FakeProximity::current->publish(false);
    Peer::fireWakeProximityTimeout(dm);
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
}

// With the display on the gesture is nothing: it must not switch it off as
// the power key would.
TEST_F(WakeGestureTest, DoubleTapDoesNothingToALitDisplay)
{
    setState("on");
    ASSERT_TRUE(lit(Peer::state(dm)));
    const DisplayState before = Peer::state(dm);

    doubleTap();
    EXPECT_EQ(Peer::state(dm), before);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_EQ(FakeProximity::created, 0);
}

// An ordinary touch is not the gesture.
TEST_F(WakeGestureTest, TouchDoesNotWakeAnOffDisplay)
{
    displayOff();

    Peer::wakeProximitySettled(dm);
    fakehw::queueTouch();
    deliverTouches();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
}

// While the phone app holds the proximity sensor for a call, an off display
// is the sensor's (off on a call): the phone is at the ear, and the gesture
// is not even checked.
TEST_F(WakeGestureTest, DoubleTapIsIgnoredWhileACallHoldsTheDisplayOff)
{
    auto r = call("/control", "setProperty", "{\"proximityEnabled\":true,\"client\":\"phoneapp\"}", true);
    ASSERT_EQ(1, boolField(r.replies[0], "returnValue"));
    ASSERT_EQ(FakeProximity::created, 1);
    setState("on");
    ASSERT_TRUE(lit(Peer::state(dm)));
    setState("off");
    ASSERT_EQ(Peer::state(dm), DisplayStateOffOnCall);

    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOffOnCall);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
}

// A suspended device: the gesture resumes it, and the display comes on with
// the resume.
TEST_F(WakeGestureTest, DoubleTapResumesASuspendedDevice)
{
    displayOff();
    Peer::suspended(dm, true);
    ASSERT_EQ(Peer::state(dm), DisplayStateOffSuspended);
    fakebus::clearRecords();

    Peer::wakeProximitySettled(dm);
    doubleTap();
    EXPECT_EQ(fakebus::callsTo(kResume).size(), 1u);

    Peer::suspended(dm, false);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

TEST_F(WakeGestureTest, CoveredDoubleTapLeavesASuspendedDeviceAsleep)
{
    displayOff();
    Peer::suspended(dm, true);
    ASSERT_EQ(Peer::state(dm), DisplayStateOffSuspended);
    fakebus::clearRecords();

    Peer::wakeProximitySettled(dm);
    FakeProximity::current->publish(true);
    doubleTap();
    EXPECT_TRUE(fakebus::callsTo(kResume).empty());

    Peer::suspended(dm, false);
    compositorDone();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
}
