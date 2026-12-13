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

#include <json.h>

namespace {

const char* const kSetDisplayState = "luna://com.webos.surfacemanager/setDisplayState";
const char* const kPrefsSet = "palm://com.palm.preferences/appProperties/setAppProperty";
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
        if (glanceStored())
            fakehw::setAppPref("glance", "{\"glance\":true}");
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
