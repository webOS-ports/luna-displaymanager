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

TEST_F(WakeGestureTest, DoubleTapLightsAnOffDisplayWhenNothingCoversIt)
{
    displayOff();

    doubleTap();
    // Not yet: the proximity sensor is asked first, and the device may not
    // go back to sleep while it is.
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_TRUE(Peer::wakeGesturePending(dm));
    EXPECT_FALSE(Peer::allowSuspend(dm));
    ASSERT_NE(FakeProximity::current, nullptr);
    ASSERT_TRUE(FakeProximity::current->running);

    // A reading does not decide by itself: the sensor is listened to until
    // it has settled.
    FakeProximity::current->publish(false);
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_TRUE(Peer::wakeGesturePending(dm));
    EXPECT_TRUE(FakeProximity::current->running);

    Peer::fireWakeProximityTimeout(dm);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    // The sensor ran for the check only.
    EXPECT_FALSE(FakeProximity::current->running);
}

// In a pocket or a bag.
TEST_F(WakeGestureTest, DoubleTapIsIgnoredWhenThePanelIsCovered)
{
    displayOff();

    doubleTap();
    ASSERT_NE(FakeProximity::current, nullptr);
    FakeProximity::current->publish(true);
    Peer::fireWakeProximityTimeout(dm);

    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_FALSE(FakeProximity::current->running);
    EXPECT_TRUE(Peer::allowSuspend(dm));

    // And the next one is checked afresh: what the sensor said last time
    // does not carry over to a check in which it says nothing.
    doubleTap();
    Peer::fireWakeProximityTimeout(dm);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

// sensorfw's hybris adaptor sends "far" when it has no value yet, and a
// sensor needs a moment after its start: covered, the Titan Pocket and the
// Nexus 5 say far first and near some hundred milliseconds later.
TEST_F(WakeGestureTest, AFarBeforeTheSensorSettlesDoesNotLightACoveredPanel)
{
    displayOff();

    doubleTap();
    ASSERT_NE(FakeProximity::current, nullptr);
    FakeProximity::current->publish(false);
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    FakeProximity::current->publish(true);
    Peer::fireWakeProximityTimeout(dm);

    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_FALSE(FakeProximity::current->running);
    EXPECT_TRUE(Peer::allowSuspend(dm));
}

// sensorfw gives the value it has while the sensor starts, inside start():
// on a BraX3 that is the only reading a check gets.
TEST_F(WakeGestureTest, AReadingGivenWhileTheSensorStartsCounts)
{
    displayOff();
    FakeProximity::onStart = 1;

    doubleTap();
    EXPECT_TRUE(Peer::wakeGesturePending(dm));
    Peer::fireWakeProximityTimeout(dm);

    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_FALSE(FakeProximity::current->running);

    FakeProximity::onStart = -1;
    doubleTap();
    Peer::fireWakeProximityTimeout(dm);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
}

// The Galaxy A3 (2015), covered: near, far, near within ten milliseconds.
TEST_F(WakeGestureTest, AStrayFarBetweenTwoNearsDoesNotLightACoveredPanel)
{
    displayOff();

    doubleTap();
    ASSERT_NE(FakeProximity::current, nullptr);
    FakeProximity::current->publish(true);
    FakeProximity::current->publish(false);
    FakeProximity::current->publish(true);
    Peer::fireWakeProximityTimeout(dm);

    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
}

// The hand that covered the sensor while it tapped has gone.
TEST_F(WakeGestureTest, TheLastReadingCountsWhenThePanelIsUncovered)
{
    displayOff();

    doubleTap();
    ASSERT_NE(FakeProximity::current, nullptr);
    FakeProximity::current->publish(true);
    FakeProximity::current->publish(false);
    Peer::fireWakeProximityTimeout(dm);
    compositorDone();

    EXPECT_TRUE(lit(Peer::state(dm)));
}

// A sensor that never answers is taken as clear.
TEST_F(WakeGestureTest, DoubleTapLightsTheDisplayWhenTheSensorStaysSilent)
{
    displayOff();

    doubleTap();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);

    Peer::fireWakeProximityTimeout(dm);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_FALSE(FakeProximity::current->running);
}

// A device with no proximity sensor has nothing to check against.
TEST_F(WakeGestureTest, DoubleTapLightsTheDisplayWithoutAProximitySensor)
{
    displayOff();
    FakeProximity::refuse = true;

    doubleTap();
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
}

// Taps while the sensor is being asked are the same wake.
TEST_F(WakeGestureTest, DoubleTapsDuringTheCheckAreOneWake)
{
    displayOff();

    doubleTap();
    doubleTap();
    doubleTap();
    EXPECT_EQ(FakeProximity::starts, 1);

    FakeProximity::current->publish(false);
    Peer::fireWakeProximityTimeout(dm);
    compositorDone();
    EXPECT_TRUE(lit(Peer::state(dm)));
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

// Switched off while a check is under way: the answer no longer matters.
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

    fakehw::queueTouch();
    deliverTouches();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
    EXPECT_FALSE(Peer::wakeGesturePending(dm));
    EXPECT_EQ(FakeProximity::created, 0);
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
    EXPECT_EQ(FakeProximity::created, 1);
}

// A suspended device: the gesture resumes it, and the display comes on with
// the resume.
TEST_F(WakeGestureTest, DoubleTapResumesASuspendedDevice)
{
    displayOff();
    Peer::suspended(dm, true);
    ASSERT_EQ(Peer::state(dm), DisplayStateOffSuspended);
    fakebus::clearRecords();

    doubleTap();
    EXPECT_TRUE(fakebus::callsTo(kResume).empty());
    FakeProximity::current->publish(false);
    EXPECT_TRUE(fakebus::callsTo(kResume).empty());
    Peer::fireWakeProximityTimeout(dm);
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

    doubleTap();
    FakeProximity::current->publish(true);
    Peer::fireWakeProximityTimeout(dm);
    EXPECT_TRUE(fakebus::callsTo(kResume).empty());

    Peer::suspended(dm, false);
    compositorDone();
    EXPECT_EQ(Peer::state(dm), DisplayStateOff);
}
