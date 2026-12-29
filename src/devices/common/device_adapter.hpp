#pragma once

/**
 * @file device_adapter.hpp
 * @brief The uniform per-family device-adapter descriptor and the single
 * dispatch point that maps an EzoDeviceType to its adapter.
 *
 * Each EZO sensor family is a small adapter module (`devices/<family>/`)
 * exposing its metadata plus stateless read/mock functions through this
 * descriptor. `adapter_for()` is the one place device-type dispatch happens —
 * a compile-time-exhaustive switch, not a registry (RuntimeState is value
 * copied, so adapters are static, stateless, and never per-device owned).
 */

#include <cstddef>
#include <cstdint>
#include <vector>

#include "devices/common/compensation.hpp"
#include "devices/common/device_type.hpp"
#include "devices/common/signal_definition.hpp"
#include "devices/common/signal_sample.hpp"
#include "i2c/status.hpp"

extern "C" {
#include "ezo_i2c.h"
#include "ezo_product.h"
}

namespace anolis_provider_ezo::devices {

struct DeviceAdapter {
    ezo_product_id_t expected_product;
    const char *type_id;
    const SignalDefinition *signals;
    std::size_t signal_count;
    i2c::Status (*read_sample)(ezo_i2c_device_t *device, std::vector<SignalSample> &out);
    // The calibration-level signal's index in `signals`, and the `Cal,?` reader
    // that fills it (#145). The level only changes when the device is
    // calibrated, so it is read at startup and after each calibration rather
    // than on every poll. -1 and nullptr for families without calibration.
    int calibration_level_signal = -1;
    i2c::Status (*read_calibration_level)(ezo_i2c_device_t *device, double *level_out) = nullptr;
    // Compensation (#146): the signals that report what the probe holds, -1 for
    // a value the family does not take; the reader, which sends the T,?, S,? or
    // P,? query and changes only that value in `reading`; and the writer that
    // sends each value given and reads its response. nullptr for families
    // without compensation.
    int temperature_compensation_signal = -1;
    int salinity_compensation_signal = -1;
    int pressure_compensation_signal = -1;
    i2c::Status (*read_compensation)(ezo_i2c_device_t *device, CompensationField field,
                                     CompensationReading *reading) = nullptr;
    i2c::Status (*write_compensation)(ezo_i2c_device_t *device, const Compensation &values) = nullptr;
};

/** @brief The adapter for a device family. Exhaustive over EzoDeviceType. */
const DeviceAdapter &adapter_for(EzoDeviceType type);

}  // namespace anolis_provider_ezo::devices
