#include "sensorinterface.h"

#include <android/looper.h>
#include <android/sensor.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>

#include "../log.h"

namespace libretrodroid {

namespace {

constexpr int SENSOR_ACCELEROMETER = 0;
constexpr int SENSOR_GYROSCOPE = 1;
constexpr int SENSOR_COUNT = 2;
constexpr int SENSOR_LOOPER_IDENT = 1;
constexpr int SENSOR_EVENT_BATCH = 16;
constexpr unsigned DEFAULT_RATE_HZ = 60;
constexpr float STANDARD_GRAVITY = 9.80665f;

struct SensorState {
    std::mutex mutex;
    ALooper* looper = nullptr;
    ASensorEventQueue* queue = nullptr;
    std::array<bool, SENSOR_COUNT> requested {};
    std::array<bool, SENSOR_COUNT> enabled {};
    std::array<unsigned, SENSOR_COUNT> rateHz {};
    std::array<std::array<float, 3>, SENSOR_COUNT> values {{ { 0.0f, 0.0f, STANDARD_GRAVITY }, { 0.0f, 0.0f, 0.0f } }};
    bool paused = false;
    int rotation = 0;
};

SensorState& sensorState() {
    static SensorState instance;
    return instance;
}

int androidSensorType(int sensor) {
    return sensor == SENSOR_ACCELEROMETER ? ASENSOR_TYPE_ACCELEROMETER : ASENSOR_TYPE_GYROSCOPE;
}

void resetValueLocked(SensorState& state, int sensor) {
    if (sensor == SENSOR_ACCELEROMETER) {
        state.values[sensor] = { 0.0f, 0.0f, STANDARD_GRAVITY };
    } else {
        state.values[sensor] = { 0.0f, 0.0f, 0.0f };
    }
}

ASensorManager* sensorManager() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return ASensorManager_getInstance();
#pragma clang diagnostic pop
}

const ASensor* defaultSensor(int sensor) {
    ASensorManager* manager = sensorManager();
    if (manager == nullptr) {
        return nullptr;
    }
    return ASensorManager_getDefaultSensor(manager, androidSensorType(sensor));
}

void drainEventsLocked(SensorState& state) {
    if (state.queue == nullptr) {
        return;
    }
    ASensorEvent events[SENSOR_EVENT_BATCH];
    ssize_t count;
    while ((count = ASensorEventQueue_getEvents(state.queue, events, SENSOR_EVENT_BATCH)) > 0) {
        for (ssize_t i = 0; i < count; i++) {
            const ASensorEvent& event = events[i];
            int sensor;
            if (event.type == ASENSOR_TYPE_ACCELEROMETER) {
                sensor = SENSOR_ACCELEROMETER;
            } else if (event.type == ASENSOR_TYPE_GYROSCOPE) {
                sensor = SENSOR_GYROSCOPE;
            } else {
                continue;
            }
            if (!state.enabled[sensor]) {
                continue;
            }
            state.values[sensor] = { event.data[0], event.data[1], event.data[2] };
        }
    }
}

int onSensorEvents(int, int, void*) {
    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.queue == nullptr) {
        return 0;
    }
    drainEventsLocked(state);
    return 1;
}

bool ensureQueueLocked(SensorState& state) {
    if (state.queue != nullptr) {
        return true;
    }
    ASensorManager* manager = sensorManager();
    if (manager == nullptr) {
        return false;
    }
    ALooper* looper = ALooper_forThread();
    if (looper == nullptr) {
        looper = ALooper_prepare(0);
    }
    if (looper == nullptr) {
        return false;
    }
    ASensorEventQueue* queue = ASensorManager_createEventQueue(
        manager,
        looper,
        SENSOR_LOOPER_IDENT,
        &onSensorEvents,
        nullptr
    );
    if (queue == nullptr) {
        return false;
    }
    ALooper_acquire(looper);
    state.looper = looper;
    state.queue = queue;
    return true;
}

bool enableLocked(SensorState& state, int sensor) {
    const ASensor* androidSensor = defaultSensor(sensor);
    if (androidSensor == nullptr || !ensureQueueLocked(state)) {
        return false;
    }
    if (!state.enabled[sensor] && ASensorEventQueue_enableSensor(state.queue, androidSensor) < 0) {
        LOGW("Sensor %d could not be enabled", sensor);
        return false;
    }
    unsigned rate = state.rateHz[sensor] > 0 ? state.rateHz[sensor] : DEFAULT_RATE_HZ;
    int32_t periodUs = std::max<int32_t>(
        ASensor_getMinDelay(androidSensor),
        static_cast<int32_t>(1000000u / std::max(rate, 1u))
    );
    ASensorEventQueue_setEventRate(state.queue, androidSensor, periodUs);
    state.enabled[sensor] = true;
    return true;
}

void disableLocked(SensorState& state, int sensor) {
    if (!state.enabled[sensor]) {
        return;
    }
    const ASensor* androidSensor = defaultSensor(sensor);
    if (androidSensor != nullptr && state.queue != nullptr) {
        ASensorEventQueue_disableSensor(state.queue, androidSensor);
    }
    state.enabled[sensor] = false;
}

}

void SensorInterface::fillInterface(retro_sensor_interface* sensorInterface) {
    sensorInterface->set_sensor_state = &libretroSetSensorState;
    sensorInterface->get_sensor_input = &libretroGetSensorInput;
}

bool SensorInterface::libretroSetSensorState(unsigned port, enum retro_sensor_action action, unsigned rate) {
    if (port != 0) {
        return false;
    }

    int sensor;
    bool enable;
    switch (action) {
        case RETRO_SENSOR_ACCELEROMETER_ENABLE:
            sensor = SENSOR_ACCELEROMETER;
            enable = true;
            break;
        case RETRO_SENSOR_ACCELEROMETER_DISABLE:
            sensor = SENSOR_ACCELEROMETER;
            enable = false;
            break;
        case RETRO_SENSOR_GYROSCOPE_ENABLE:
            sensor = SENSOR_GYROSCOPE;
            enable = true;
            break;
        case RETRO_SENSOR_GYROSCOPE_DISABLE:
            sensor = SENSOR_GYROSCOPE;
            enable = false;
            break;
        default:
            return false;
    }

    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!enable) {
        state.requested[sensor] = false;
        disableLocked(state, sensor);
        resetValueLocked(state, sensor);
        return true;
    }

    if (defaultSensor(sensor) == nullptr) {
        LOGI("Sensor %d requested by the core, not available on this device", sensor);
        return false;
    }
    state.requested[sensor] = true;
    state.rateHz[sensor] = rate;
    LOGI("Sensor %d requested by the core at %u Hz", sensor, rate);
    if (state.paused) {
        return true;
    }
    return enableLocked(state, sensor);
}

float SensorInterface::libretroGetSensorInput(unsigned port, unsigned id) {
    if (port != 0) {
        return 0.0f;
    }

    int sensor;
    unsigned axis;
    if (id <= RETRO_SENSOR_ACCELEROMETER_Z) {
        sensor = SENSOR_ACCELEROMETER;
        axis = id - RETRO_SENSOR_ACCELEROMETER_X;
    } else if (id <= RETRO_SENSOR_GYROSCOPE_Z) {
        sensor = SENSOR_GYROSCOPE;
        axis = id - RETRO_SENSOR_GYROSCOPE_X;
    } else {
        return 0.0f;
    }

    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    drainEventsLocked(state);

    const std::array<float, 3>& value = state.values[sensor];
    float x = value[0];
    float y = value[1];
    switch (state.rotation) {
        case 1:
            x = -value[1];
            y = value[0];
            break;
        case 2:
            x = -value[0];
            y = -value[1];
            break;
        case 3:
            x = value[1];
            y = -value[0];
            break;
        default:
            break;
    }

    switch (axis) {
        case 0:
            return x;
        case 1:
            return y;
        default:
            return value[2];
    }
}

void SensorInterface::setDisplayRotation(int rotation) {
    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.rotation = rotation & 3;
}

void SensorInterface::pause() {
    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.paused = true;
    for (int sensor = 0; sensor < SENSOR_COUNT; sensor++) {
        disableLocked(state, sensor);
    }
}

void SensorInterface::resume() {
    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.paused = false;
    for (int sensor = 0; sensor < SENSOR_COUNT; sensor++) {
        if (state.requested[sensor] && !state.enabled[sensor]) {
            enableLocked(state, sensor);
        }
    }
}

void SensorInterface::reset() {
    SensorState& state = sensorState();
    std::lock_guard<std::mutex> lock(state.mutex);
    for (int sensor = 0; sensor < SENSOR_COUNT; sensor++) {
        disableLocked(state, sensor);
        state.requested[sensor] = false;
        state.rateHz[sensor] = 0;
        resetValueLocked(state, sensor);
    }
    if (state.queue != nullptr) {
        ASensorManager* manager = sensorManager();
        if (manager != nullptr) {
            ASensorManager_destroyEventQueue(manager, state.queue);
        }
        state.queue = nullptr;
    }
    if (state.looper != nullptr) {
        ALooper_release(state.looper);
        state.looper = nullptr;
    }
    state.paused = false;
}

}
