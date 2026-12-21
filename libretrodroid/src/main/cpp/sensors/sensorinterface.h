#ifndef LIBRETRODROID_SENSORINTERFACE_H
#define LIBRETRODROID_SENSORINTERFACE_H

#include "libretro.h"

namespace libretrodroid {

class SensorInterface {
public:
    static void fillInterface(retro_sensor_interface* sensorInterface);
    static void setDisplayRotation(int rotation);
    static void pause();
    static void resume();
    static void reset();

private:
    static bool RETRO_CALLCONV libretroSetSensorState(unsigned port, enum retro_sensor_action action, unsigned rate);
    static float RETRO_CALLCONV libretroGetSensorInput(unsigned port, unsigned id);
};

}

#endif
