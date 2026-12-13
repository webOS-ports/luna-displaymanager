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

#ifndef DM_TEST_FAKEPROXIMITY_H
#define DM_TEST_FAKEPROXIMITY_H

/*
 * The proximity sensor, stood in for by a Qt Sensors backend that a test
 * registers (registerFakeProximity) as sensorfw's is on a device. Each test
 * file has its own copy.
 */

#include <QProximitySensor>
#include <QtSensors/qsensorbackend.h>
#include <QtSensors/qsensormanager.h>

namespace {

const char kProximityId[] = "test.proximity";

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
    static inline FakeProximity* current = nullptr;
    static inline int created = 0;
    static inline int starts = 0;
    static inline bool refuse = false;
    static inline int onStart = 0;   // reading given inside start(): 0 none, 1 covered, -1 clear

private:
    QProximityReading m_reading;
    quint64 m_timestamp = 0;
};


class FakeProximityFactory : public QSensorBackendFactory {
public:
    QSensorBackend* createBackend(QSensor* sensor) override { return new FakeProximity(sensor); }
};

FakeProximityFactory factory;

} // namespace

#endif // DM_TEST_FAKEPROXIMITY_H
