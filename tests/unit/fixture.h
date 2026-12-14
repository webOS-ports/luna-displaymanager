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

#ifndef DM_TEST_FIXTURE_H
#define DM_TEST_FIXTURE_H

#include "DisplayManager.h"
#include "fakebus.h"
#include "fakehost.h"
#include "fakehw.h"

#include <gtest/gtest.h>

#include <string>

#include <sys/timerfd.h>

// What the tests may read of DisplayManager's private state.
struct DisplayManagerTestPeer {
    static int32_t charger(DisplayManager* dm) { return dm->m_chargerConnected; }
    static int32_t batteryLevel(DisplayManager* dm) { return dm->m_batteryL; }
    static int32_t dnast(DisplayManager* dm) { return dm->m_dnast; }
    static bool chargerHold(DisplayManager* dm) { return dm->m_chargerDNASTHeld; }
    static void setOnWhenConnected(DisplayManager* dm, bool on) { dm->m_onWhenConnected = on; }
    static DisplayState state(DisplayManager* dm) { return dm->currentState(); }
    static bool backlightOn(DisplayManager* dm) { return dm->m_backlightIsOn; }
    static bool wakeGesturePending(DisplayManager* dm) { return dm->m_wakeGesturePending; }
    static bool allowSuspend(DisplayManager* dm) { return dm->allowSuspend(); }
    // What the main loop does when the sensor's settling time is over.
    static void fireWakeProximityTimeout(DisplayManager* dm) { dm->wakeProximityTimeout(); }
    static bool wakeProximityWatching(DisplayManager* dm) { return dm->m_wakeProximityWatching; }
    // As if the machine's luna.conf said [Display] LowPowerDisplay.
    static void setGlanceSupported(DisplayManager* dm, bool s) { dm->m_glanceSupported = s; }
    static bool glanceShown(DisplayManager* dm) { return dm->m_glanceShown; }
    // The wait for the shell to draw the glance on a lit panel.
    static bool glanceDrawWaiting(DisplayManager* dm) { return dm->m_glanceDrawTimer->running(); }
    static void fireGlanceDrawTimer(DisplayManager* dm) { dm->stopGlanceDrawWait(); dm->glanceDrawTimeout(); }
    static int glanceDrawers(DisplayManager* dm) { return dm->m_glanceDrawers; }
    // The wait for the glance's face, with "doze" held.
    static bool glanceFaceWaiting(DisplayManager* dm) { return dm->m_glanceFaceTimer->running(); }
    static void fireGlanceFaceTimer(DisplayManager* dm) { dm->m_glanceFaceTimer->stop(); dm->glanceFaceTimeout(); }
    // The compositor's reply not coming in time.
    static void fireCompositorTimer(DisplayManager* dm) { dm->m_compositorTimer->stop(); dm->compositorTimeout(); }
    static int glanceBrightness(DisplayManager* dm) { return dm->m_glanceBrightness; }
    static void setOnCall(DisplayManager* dm, bool c) { dm->m_onCall = c; }
    static bool glanceTimerRunning(DisplayManager* dm) { return dm->m_glanceAlarmArmed; }
    static void fireGlanceTimer(DisplayManager* dm) { dm->disarmGlanceAlarm(); dm->glanceTimeoutFired(); }
    // The timeout as the kernel would deliver it, through the timerfd.
    static bool armGlanceAlarmMs(DisplayManager* dm, long ms)
    {
        struct itimerspec spec = {};
        spec.it_value.tv_sec = ms / 1000;
        spec.it_value.tv_nsec = (ms % 1000) * 1000000L;
        return dm->m_glanceAlarmFd >= 0 && timerfd_settime(dm->m_glanceAlarmFd, 0, &spec, NULL) == 0;
    }
    static void setGlanceMinBattery(DisplayManager* dm, int p) { dm->m_glanceMinBattery = p; }
    static void setGlanceDozeSuspend(DisplayManager* dm, bool s) { dm->m_glanceDozeSuspend = s; }
    static bool glanceTickArmed(DisplayManager* dm) { return dm->m_glanceTickArmed; }
    static bool glanceTickAwake(DisplayManager* dm) { return dm->m_glanceTickAwake != 0; }
    static void fireGlanceTick(DisplayManager* dm) { dm->glanceTicked(); }
    static void endGlanceTickAwake(DisplayManager* dm)
    {
        g_source_remove(dm->m_glanceTickAwake);
        DisplayManager::glanceTickAwakeOver(dm);
    }
    // Seconds until the next tick as the kernel has it, or -1.
    static long glanceTickDueIn(DisplayManager* dm)
    {
        struct itimerspec spec = {};
        if (dm->m_glanceTickFd < 0 || timerfd_gettime(dm->m_glanceTickFd, &spec) < 0)
            return -1;
        return spec.it_value.tv_sec + (spec.it_value.tv_nsec ? 1 : 0);
    }
    // The tick as the kernel would deliver it, through the timerfd, in ms.
    static bool armGlanceTickMs(DisplayManager* dm, long ms)
    {
        struct itimerspec spec = {};
        spec.it_value.tv_sec = ms / 1000;
        spec.it_value.tv_nsec = (ms % 1000) * 1000000L;
        return dm->m_glanceTickFd >= 0 && timerfd_settime(dm->m_glanceTickFd, 0, &spec, NULL) == 0;
    }
    // As if the sensor had been running for its settling time already.
    static void wakeProximitySettled(DisplayManager* dm) { dm->m_wakeProximitySince -= G_USEC_PER_SEC; }
    static void suspended(DisplayManager* dm, bool s) { dm->setSuspended(s); }
    static void requestCurrentLocation(DisplayManager* dm) { dm->requestCurrentLocation(); }
    static int32_t alertState(DisplayManager* dm) { return dm->m_alertState; }
    static bool alertTimerRunning(DisplayManager* dm) { return dm->m_alertTimer->running(); }
    // What the main loop would do when the timers expire.
    static void fireAlertTimer(DisplayManager* dm) { dm->alertTimerCallback(); }
    static void fireBannerWake(DisplayManager* dm) { dm->bannerWakeCallback(); }
    static DisplayLockState lockState(DisplayManager* dm) { return dm->m_lockState; }
    static size_t pendingUnlocks(DisplayManager* dm) { return dm->m_pendingUnlocks.size(); }
    static bool compassReply(LSHandle* sh, LSMessage* m, void* ctx)
    {
        return DisplayManager::updateCompassBearingInfo(sh, m, ctx);
    }
};

using Peer = DisplayManagerTestPeer;

// A fresh DisplayManager on a clean bus for every test.
class DisplayManagerTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        fakebus::reset();
        fakehw::reset();
        fakehost::reset();
        setUpHost();
        dm = new DisplayManager();
    }

    void TearDown() override
    {
        delete dm;
        dm = nullptr;
    }

    // What the host lacks for this test, before the DisplayManager is made.
    virtual void setUpHost() {}

    // Call a com.palm.display method as a client would.
    fakebus::MethodResult call(const std::string& category, const std::string& method,
                               const std::string& payload, bool subscribe = false,
                               const std::string& sender = "com.example.test")
    {
        return fakebus::callMethod("com.palm.display", category, method, payload, sender, subscribe);
    }

    DisplayManager* dm = nullptr;
};

// Payloads a client can send that are not what a method expects. Every
// handler gets each of them; none may crash, hang or leak.
extern const char* const kHostilePayloads[];
extern const size_t kHostilePayloadCount;

#endif
