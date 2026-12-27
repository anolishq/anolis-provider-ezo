#include "core/ezo_provider_runtime.hpp"

#include <google/protobuf/timestamp.pb.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "anolis/deviceprovider/v1/health.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/telemetry.pb.h"
#include "anolis/deviceprovider/v1/types.pb.h"
#include "anolis/deviceprovider/v1/value.pb.h"
#include "anolis/provider_sdk/host_check.hpp"
#include "anolis/provider_sdk/quality.hpp"
#include "anolis/provider_sdk/result.hpp"
#include "config/provider_config.hpp"
#include "core/runtime_state.hpp"
#include "devices/common/device_adapter.hpp"
#include "devices/common/sample_helpers.hpp"
#include "i2c/ezo_i2c_bridge.hpp"
#include "logging/logger.hpp"

extern "C" {
#include "ezo_control.h"
#include "ezo_do.h"
#include "ezo_i2c.h"
#include "ezo_ph.h"
#include "ezo_product.h"
}

#ifndef ANOLIS_PROVIDER_EZO_VERSION
#define ANOLIS_PROVIDER_EZO_VERSION "0.0.0"
#endif

namespace anolis_provider_ezo {
namespace {

namespace adpp = anolis::deviceprovider::v1;
namespace sdk = anolis::provider_sdk;
using adpp::FunctionSpec;
using adpp::SignalValue;
using adpp::Status;

// Freshness comes from runtime::stale_after_ms — the same function that
// declares SignalSpec.stale_after_ms to the runtime. This file used to carry
// its own copy of the derivation, so the provider's STALE decision and the
// bound it advertised could drift apart (ezo#114).
int stale_after_ms(const runtime::RuntimeState& state) { return runtime::stale_after_ms(state.config); }

Status::Code map_i2c_status_code(i2c::StatusCode code) {
    switch (code) {
        case i2c::StatusCode::Ok:
            return Status::CODE_OK;
        case i2c::StatusCode::InvalidArgument:
            return Status::CODE_INVALID_ARGUMENT;
        case i2c::StatusCode::NotFound:
            return Status::CODE_NOT_FOUND;
        case i2c::StatusCode::Unavailable:
            return Status::CODE_UNAVAILABLE;
        case i2c::StatusCode::DeadlineExceeded:
            return Status::CODE_DEADLINE_EXCEEDED;
        case i2c::StatusCode::Cancelled:
            return Status::CODE_UNAVAILABLE;
        case i2c::StatusCode::Internal:
            return Status::CODE_INTERNAL;
    }
    return Status::CODE_INTERNAL;
}

google::protobuf::Timestamp to_proto_timestamp(std::chrono::system_clock::time_point time_point) {
    google::protobuf::Timestamp timestamp;
    const auto epoch = time_point.time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(epoch);
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(epoch - seconds);
    timestamp.set_seconds(seconds.count());
    timestamp.set_nanos(static_cast<int32_t>(nanos.count()));
    return timestamp;
}

const runtime::ActiveDevice* find_device(const runtime::RuntimeState& state, const std::string& device_id) {
    auto it = std::find_if(state.active_devices.begin(), state.active_devices.end(),
                           [&device_id](const runtime::ActiveDevice& device) { return device.spec.id == device_id; });
    return it == state.active_devices.end() ? nullptr : &(*it);
}

const FunctionSpec* find_function_by_id(const runtime::ActiveDevice& device, uint32_t function_id) {
    for (const auto& function : device.capabilities.functions()) {
        if (function.function_id() == function_id) {
            return &function;
        }
    }
    return nullptr;
}

const FunctionSpec* find_function_by_name(const runtime::ActiveDevice& device, const std::string& function_name) {
    for (const auto& function : device.capabilities.functions()) {
        if (function.name() == function_name) {
            return &function;
        }
    }
    return nullptr;
}

int find_signal_index(const runtime::ActiveDevice& device, const std::string& signal_id) {
    for (int i = 0; i < device.capabilities.signals_size(); ++i) {
        if (device.capabilities.signals(i).signal_id() == signal_id) {
            return i;
        }
    }
    return -1;
}

// The D1 conversion: ezo's cached per-family SignalSample -> a proto SignalValue
// with quality_from-stamped quality + the rich per-signal metadata. Unchanged from
// the pre-migration read path except it now lives here and uses sdk::quality_from
// (identical to ezo's old devices::quality_from).
void populate_signal_value(const runtime::RuntimeState& state, const runtime::ActiveDevice& device, size_t signal_index,
                           SignalValue* value) {
    if (value == nullptr || signal_index >= static_cast<size_t>(device.capabilities.signals_size())) {
        return;
    }

    const auto& signal_spec = device.capabilities.signals(static_cast<int>(signal_index));
    value->set_signal_id(signal_spec.signal_id());
    value->mutable_value()->set_type(adpp::VALUE_TYPE_DOUBLE);
    *value->mutable_timestamp() = to_proto_timestamp(device.sample.sampled_at);

    const runtime::SignalSample* signal_sample = nullptr;
    if (signal_index < device.sample.signals.size()) {
        signal_sample = &device.sample.signals[signal_index];
    }
    if (signal_sample != nullptr && signal_sample->has_value) {
        value->mutable_value()->set_double_value(signal_sample->value);
    }

    const auto now = std::chrono::system_clock::now();
    const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - device.sample.sampled_at);
    const auto stale_ms = stale_after_ms(state);

    SignalValue::Quality quality = SignalValue::QUALITY_UNKNOWN;  // no sample slot -> unknown
    if (signal_sample != nullptr) {
        quality = sdk::quality_from(signal_sample->available, signal_sample->has_value, device.sample.last_read_ok,
                                    age_ms.count(), stale_ms);
    }
    value->set_quality(quality);

    (*value->mutable_metadata())["age_ms"] = std::to_string(age_ms.count());
    (*value->mutable_metadata())["stale_after_ms"] = std::to_string(stale_ms);
    (*value->mutable_metadata())["sample_success_count"] = std::to_string(device.sample.success_count);
    (*value->mutable_metadata())["sample_failure_count"] = std::to_string(device.sample.failure_count);
    if (!device.sample.last_error.empty()) {
        (*value->mutable_metadata())["last_error"] = device.sample.last_error;
    }
    if (signal_sample != nullptr && !signal_sample->available) {
        (*value->mutable_metadata())["unavailable"] = "true";
        (*value->mutable_metadata())["unavailable_reason"] = signal_sample->unavailable_reason;
    }
}

// The validated arguments of one control call, copied into its bus job (#138).
struct ControlArgs {
    bool led_enabled = false;
    int calibration_point = 0;  // index into calibration_points() for the device type
    double reference_ph = 0.0;
    devices::Compensation compensation;  // set_compensation's values (#146)
    // A DO calibration runs at the default compensation, then sends these back:
    // the values set, or else the ones the probe held before.
    devices::Compensation restore;
};

// The calibration points calibrate accepts, in the driver's enum order (#90).
std::vector<std::string> calibration_points(EzoDeviceType type) {
    if (type == EzoDeviceType::Ph) {
        return {"mid", "low", "high"};
    }
    if (type == EzoDeviceType::Do) {
        return {"atmospheric", "zero"};
    }
    return {};
}

std::optional<sdk::AdapterCallResult> validate_calibrate_args(EzoDeviceType type, const sdk::ValueMap& args,
                                                              ControlArgs* out) {
    const std::vector<std::string> points = calibration_points(type);
    const auto point = args.find("point");
    if (point == args.end()) {
        return sdk::call_invalid_argument("missing required arg 'point'");
    }
    if (point->second.type() != adpp::VALUE_TYPE_STRING) {
        return sdk::call_invalid_argument("arg 'point' must be VALUE_TYPE_STRING");
    }
    const auto chosen = std::find(points.begin(), points.end(), point->second.string_value());
    if (chosen == points.end()) {
        std::string names;
        for (const auto& name : points) {
            names += (names.empty() ? "" : ", ") + name;
        }
        return sdk::call_invalid_argument("arg 'point' must be one of: " + names);
    }
    out->calibration_point = static_cast<int>(chosen - points.begin());

    if (type != EzoDeviceType::Ph) {
        if (args.size() != 1) {
            return sdk::call_invalid_argument("calibrate accepts only one arg: point");
        }
        return std::nullopt;
    }

    const auto reference = args.find("reference_ph");
    if (reference == args.end()) {
        return sdk::call_invalid_argument("missing required arg 'reference_ph'");
    }
    if (args.size() != 2) {
        return sdk::call_invalid_argument("calibrate accepts only two args: point, reference_ph");
    }
    if (reference->second.type() != adpp::VALUE_TYPE_DOUBLE) {
        return sdk::call_invalid_argument("arg 'reference_ph' must be VALUE_TYPE_DOUBLE");
    }
    const double value = reference->second.double_value();
    if (!std::isfinite(value)) {
        return sdk::call_invalid_argument("arg 'reference_ph' must be finite");
    }
    if (value < 0.0 || value > 14.0) {
        return sdk::call_out_of_range("arg 'reference_ph' must be between 0 and 14");
    }
    out->reference_ph = value;
    return std::nullopt;
}

// set_compensation's args (#146): temperature_c, required; DO also takes
// salinity_us_cm and pressure_kpa.
std::optional<sdk::AdapterCallResult> validate_compensation_args(EzoDeviceType type, const sdk::ValueMap& args,
                                                                 ControlArgs* out) {
    struct Field {
        const char* name;
        double min;
        double max;
        std::optional<double>* target;
    };
    std::vector<Field> fields = {
        {"temperature_c", devices::kMinTemperatureC, devices::kMaxTemperatureC, &out->compensation.temperature_c}};
    if (type == EzoDeviceType::Do) {
        fields.push_back({"salinity_us_cm", devices::kMinSalinityUsCm, devices::kMaxSalinityUsCm,
                          &out->compensation.salinity_us_cm});
        fields.push_back(
            {"pressure_kpa", devices::kMinPressureKpa, devices::kMaxPressureKpa, &out->compensation.pressure_kpa});
    }

    for (const auto& [name, value] : args) {
        const auto field =
            std::find_if(fields.begin(), fields.end(), [&name](const Field& f) { return name == f.name; });
        if (field == fields.end()) {
            return sdk::call_invalid_argument("set_compensation does not take arg '" + name + "'");
        }
        if (value.type() != adpp::VALUE_TYPE_DOUBLE) {
            return sdk::call_invalid_argument("arg '" + name + "' must be VALUE_TYPE_DOUBLE");
        }
        const double number = value.double_value();
        if (!std::isfinite(number)) {
            return sdk::call_invalid_argument("arg '" + name + "' must be finite");
        }
        if (number < field->min || number > field->max) {
            return sdk::call_out_of_range(
                std::format("arg '{}' must be between {} and {}", name, field->min, field->max));
        }
        *field->target = number;
    }
    if (!out->compensation.temperature_c) {
        return sdk::call_invalid_argument("missing required arg 'temperature_c'");
    }
    return std::nullopt;
}

// Check a call's args before any bus work. Returns the error result, or nullopt
// with *out filled.
std::optional<sdk::AdapterCallResult> validate_call_args(uint32_t function_id, EzoDeviceType type,
                                                         const sdk::ValueMap& args, ControlArgs* out) {
    switch (function_id) {
        case runtime::kFunctionFind:
        case runtime::kFunctionSleep:
        case runtime::kFunctionClearCalibration:
            if (!args.empty()) {
                return sdk::call_invalid_argument("function does not accept args");
            }
            return std::nullopt;
        case runtime::kFunctionSetLed: {
            const auto it = args.find("enabled");
            if (it == args.end()) {
                return sdk::call_invalid_argument("missing required arg 'enabled'");
            }
            if (args.size() != 1) {
                return sdk::call_invalid_argument("set_led accepts only one arg: enabled");
            }
            if (it->second.type() != adpp::VALUE_TYPE_BOOL) {
                return sdk::call_invalid_argument("arg 'enabled' must be VALUE_TYPE_BOOL");
            }
            out->led_enabled = it->second.bool_value();
            return std::nullopt;
        }
        case runtime::kFunctionCalibrate:
            return validate_calibrate_args(type, args, out);
        case runtime::kFunctionSetCompensation:
            return validate_compensation_args(type, args, out);
        default:
            return sdk::call_invalid_argument("unsupported function_id");
    }
}

// A call's deadline covers the command's own wait plus this much for the
// response read and any re-reads, as a sample read's covers its latency.
constexpr int kResponseHeadroomMs = 1500;
// Decimals sent with a pH reference value, as in Cal,mid,7.00.
constexpr uint8_t kReferencePhDecimals = 2;

// Execute one control call through the serialized I2C executor. In mock mode the
// canned bus answers the send, so the same path runs for real and mock. Returns
// a neutral AdapterCallResult.
sdk::AdapterCallResult execute_safe_call(const runtime::ActiveDevice& device, uint32_t function_id,
                                         const ControlArgs& args, int timeout_ms) {
    const EzoDeviceType type = device.spec.type;
    const ezo_product_id_t product_id = devices::adapter_for(type).expected_product;
    if (product_id == EZO_PRODUCT_UNKNOWN) {
        return {false, Status::CODE_INTERNAL, "unsupported configured device type for control call"};
    }

    // The deadline is at least the command's wait plus the headroom, so a
    // command the device runs is not reported as timed out (#144). calibrate
    // waits as a calibration command; every other function is a generic one.
    const ezo_command_kind_t kind =
        function_id == runtime::kFunctionCalibrate ? EZO_COMMAND_CALIBRATION : EZO_COMMAND_GENERIC;
    ezo_timing_hint_t command_wait{};
    if (ezo_product_resolve_timing_hint(product_id, EZO_PRODUCT_TRANSPORT_I2C, kind, &command_wait) != EZO_OK) {
        return {false, Status::CODE_INTERNAL, "no command timing for the configured device type"};
    }
    ezo_timing_hint_t generic_wait{};
    if (ezo_product_resolve_timing_hint(product_id, EZO_PRODUCT_TRANSPORT_I2C, EZO_COMMAND_GENERIC, &generic_wait) !=
        EZO_OK) {
        return {false, Status::CODE_INTERNAL, "no command timing for the configured device type"};
    }
    // set_compensation sends up to three commands; a DO calibration sends three
    // before Cal and three after (#146). Each adds a generic command's wait, and
    // the one headroom covers the re-reads: a DO calibration gets 1.3 s, 6 x
    // 300 ms and 1.5 s, inside the runtime's 5 s call timeout.
    int extra_commands = 0;
    const bool do_calibration = function_id == runtime::kFunctionCalibrate && type == EzoDeviceType::Do;
    if (function_id == runtime::kFunctionSetCompensation) {
        extra_commands = 2;
    } else if (do_calibration) {
        extra_commands = 6;
    }
    const std::chrono::milliseconds timeout(
        std::max(timeout_ms, static_cast<int>(command_wait.wait_ms) + kResponseHeadroomMs +
                                 extra_commands * static_cast<int>(generic_wait.wait_ms)));
    const auto write_compensation = devices::adapter_for(type).write_compensation;

    // The job captures by value: it can outlive this call (#138).
    const auto address = static_cast<uint8_t>(device.spec.address);
    const i2c::Status status = runtime::submit_i2c_job(
        "call:" + std::to_string(function_id) + ":" + device.spec.id, timeout,
        [address, function_id, type, product_id, args, do_calibration, write_compensation](i2c::I2cBus& bus) {
            i2c::EzoDeviceBinding binding;
            i2c::Status bind_status = i2c::bind_ezo_i2c_device(bus, address, binding);
            if (!bind_status.is_ok()) {
                return bind_status;
            }

            if (function_id == runtime::kFunctionSetCompensation) {
                if (write_compensation == nullptr) {
                    return devices::make_status(i2c::StatusCode::InvalidArgument, "unsupported function_id");
                }
                return write_compensation(&binding.device, args.compensation);
            }
            // The DO datasheet calibrates at the default compensation; a point
            // stored at any other leaves every later reading off (#146).
            if (do_calibration) {
                const i2c::Status defaults =
                    write_compensation(&binding.device, devices::Compensation{devices::kDoDefaultTemperatureC,
                                                                              devices::kDoDefaultSalinityUsCm,
                                                                              devices::kDoDefaultPressureKpa});
                if (!defaults.is_ok()) {
                    (void)write_compensation(&binding.device, args.restore);
                    return devices::make_status(defaults.code,
                                                "could not set the default compensation a DO calibration needs, "
                                                "so the calibration was not sent: " +
                                                    defaults.message);
                }
            }

            ezo_timing_hint_t hint{};
            ezo_result_t result = EZO_ERR_INVALID_ARGUMENT;
            switch (function_id) {
                case runtime::kFunctionFind:
                    result = ezo_control_send_find_i2c(&binding.device, product_id, &hint);
                    break;
                case runtime::kFunctionSetLed:
                    result =
                        ezo_control_send_led_set_i2c(&binding.device, product_id, args.led_enabled ? 1U : 0U, &hint);
                    break;
                case runtime::kFunctionSleep:
                    result = ezo_control_send_sleep_i2c(&binding.device, product_id, &hint);
                    break;
                case runtime::kFunctionCalibrate:
                    result = type == EzoDeviceType::Ph
                                 ? ezo_ph_send_calibration_i2c(
                                       &binding.device, static_cast<ezo_ph_calibration_point_t>(args.calibration_point),
                                       args.reference_ph, kReferencePhDecimals, &hint)
                                 : ezo_do_send_calibration_i2c(
                                       &binding.device, static_cast<ezo_do_calibration_point_t>(args.calibration_point),
                                       &hint);
                    break;
                case runtime::kFunctionClearCalibration:
                    result = type == EzoDeviceType::Ph ? ezo_ph_send_clear_calibration_i2c(&binding.device, &hint)
                                                       : ezo_do_send_clear_calibration_i2c(&binding.device, &hint);
                    break;
                default:
                    return devices::make_status(i2c::StatusCode::InvalidArgument, "unsupported function_id");
            }

            if (result != EZO_OK) {
                return devices::status_from_ezo_result(result, "send control command");
            }
            devices::wait_for_timing_hint(&binding.device, hint);
            // The datasheets say not to read the status byte after Sleep.
            if (function_id == runtime::kFunctionSleep) {
                return i2c::Status::ok();
            }
            const i2c::Status response = devices::read_command_response(&binding.device);
            // Sent back whether or not the calibration took; a failure here is
            // what the read-back after the call shows, and the next check fixes.
            if (do_calibration) {
                (void)write_compensation(&binding.device, args.restore);
            }
            return response;
        });
    return {status.is_ok(), map_i2c_status_code(status.code), status.message};
}

}  // namespace

sdk::ProviderMetadata EzoProviderRuntime::metadata() const {
    sdk::ProviderMetadata meta;
    meta.name = "anolis-provider-ezo";
    meta.version = ANOLIS_PROVIDER_EZO_VERSION;
    meta.protocol_version = "v1";
    // The SDK's handle_hello injects transport + max_frame_bytes; supply only ezo's
    // extra advertisements (preserves the pre-migration Hello metadata).
    meta.hello_extra["supports_wait_ready"] = "true";
    meta.hello_extra["discovery_mode"] = "manual";
    meta.hello_extra["i2c_execution_model"] = "single_executor";
    meta.hello_extra["coverage"] = "all_families";
    return meta;
}

sdk::ReadinessReport EzoProviderRuntime::readiness() const {
    const runtime::RuntimeState state = runtime::snapshot();
    sdk::ReadinessReport r;
    r.ready = state.ready;
    r.configured_device_count = static_cast<int>(state.config.devices.size());
    for (const auto& device : state.active_devices) {
        r.successful_device_ids.push_back(device.spec.id);
    }
    for (const auto& excluded : state.excluded_devices) {
        r.failed_devices.push_back({excluded.spec.id, to_string(excluded.spec.type), excluded.reason});
    }
    r.startup_policy = "strict";  // ezo is strict-partial (excludes failed devices, serves the rest)
    r.provider_impl = "ezo";

    // Restore ezo's pre-migration WaitReady diagnostics surface (thinned by the
    // SDK migration). The SDK's handle_wait_ready already emits device_count,
    // startup_*, provider_version and provider_impl from the structured report;
    // these are the ezo-specific extras it merges verbatim. (anolis-provider-ezo#88)
    const auto ready_point = state.ready ? state.ready_at : std::chrono::system_clock::now();
    const auto init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(ready_point - state.started_at).count();
    int64_t uptime_ms = 0;
    if (state.started_at.time_since_epoch().count() > 0) {
        const auto now = std::chrono::system_clock::now();
        uptime_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - state.started_at).count();
    }
    uint64_t call_success_total = 0;
    uint64_t call_failure_total = 0;
    for (const auto& device : state.active_devices) {
        call_success_total += device.call_success_count;
        call_failure_total += device.call_failure_count;
    }

    auto& diag = r.extra_diagnostics;
    diag["init_time_ms"] = std::to_string(init_ms < 0 ? 0 : init_ms);
    diag["ready"] = state.ready ? "true" : "false";
    diag["uptime_ms"] = std::to_string(uptime_ms);
    diag["configured_device_count"] = std::to_string(state.config.devices.size());
    diag["active_device_count"] = std::to_string(state.active_devices.size());
    diag["excluded_device_count"] = std::to_string(state.excluded_devices.size());
    diag["call_success_total"] = std::to_string(call_success_total);
    diag["call_failure_total"] = std::to_string(call_failure_total);
    diag["startup_message"] = state.startup_message;
    diag["bus_path"] = state.config.bus_path;
    diag["i2c_executor_running"] = state.i2c_executor_running ? "true" : "false";
    diag["i2c_queue_depth"] = std::to_string(state.i2c_metrics.queue_depth);
    diag["i2c_jobs_submitted"] = std::to_string(state.i2c_metrics.submitted);
    diag["i2c_jobs_timed_out"] = std::to_string(state.i2c_metrics.timed_out);
    diag["i2c_status"] = state.i2c_status_message;
    // Standard host-check keys (executable profile v1 §3): host_check, and
    // host_unmet when something is unmet.
    for (auto& [key, value] : sdk::host_check::readiness_diagnostics(state.host_requirements)) {
        diag[key] = std::move(value);
    }
    return r;
}

sdk::DeviceHealthExtra EzoProviderRuntime::device_health(const std::string& device_id) const {
    // Restore ezo's pre-migration per-device metrics + STATE nuance (ezo#87) from
    // ONE snapshot, so last_seen, the age metrics, and the derived state are a
    // single atomic view. For a live device the SDK's readiness-derived state
    // (active -> OK) is overridden here via DeviceHealthExtra.state (SDK v0.1.5);
    // excluded devices keep the SDK's UNREACHABLE.
    const runtime::RuntimeState state = runtime::snapshot();
    sdk::DeviceHealthExtra extra;
    auto& m = extra.metrics;

    if (const runtime::ActiveDevice* device = find_device(state, device_id)) {
        m["type"] = to_string(device->spec.type);
        m["address"] = format_i2c_address(device->spec.address);
        m["sample_success_count"] = std::to_string(device->sample.success_count);
        m["sample_failure_count"] = std::to_string(device->sample.failure_count);
        m["call_success_count"] = std::to_string(device->call_success_count);
        m["call_failure_count"] = std::to_string(device->call_failure_count);
        if (devices::adapter_for(device->spec.type).read_compensation != nullptr) {
            m["compensation_reapplied_count"] = std::to_string(device->compensation_reapplied_count);
        }
        // Transport-level io counters (ezo#100): bus/electrical health only —
        // protocol-level failures (garbage payloads, EZO not-ready) surface in
        // the sample_*/call_* counters above. Shared key vocabulary with other
        // providers; magnitudes count raw I2C transactions, not logical ops.
        const i2c::IoStats io = runtime::io_stats_for(static_cast<uint8_t>(device->spec.address));
        m["io_ok"] = std::to_string(io.ok);
        m["io_failed"] = std::to_string(io.failed);
        m["io_retried_attempts"] = std::to_string(io.retried_attempts);
        if (!device->startup_product_code.empty()) {
            m["startup_product_code"] = device->startup_product_code;
        }
        if (!device->startup_firmware_version.empty()) {
            m["startup_firmware"] = device->startup_firmware_version;
        }
        const auto now = std::chrono::system_clock::now();
        if (device->sample.has_sample) {
            const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - device->sample.sampled_at);
            m["sample_age_ms"] = std::to_string(age_ms.count());
            m["sample_stale_after_ms"] = std::to_string(stale_after_ms(state));
            extra.last_seen = to_proto_timestamp(device->sample.sampled_at);
        }
        if (device->has_last_call) {
            m["last_call_function"] = device->last_call_function;
            m["last_call_ok"] = device->last_call_ok ? "true" : "false";
            const auto last_call_age_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - device->last_call_at);
            m["last_call_age_ms"] = std::to_string(last_call_age_ms.count());
            if (!device->last_call_error.empty()) {
                m["last_call_error"] = device->last_call_error;
            }
        }
        if (!device->sample.last_error.empty()) {
            m["last_error"] = device->sample.last_error;
        }

        // ezo#87: derive the live device's runtime state, which readiness() alone
        // cannot express. FAULT (last read failed) and STALE (sample too old) are
        // distinct; a fresh, successful read is OK; an active device with no
        // sample yet is UNREACHABLE.
        if (!device->sample.has_sample) {
            extra.state = adpp::DeviceHealth::STATE_UNREACHABLE;
            extra.message = "no sample available yet";
        } else if (!device->sample.last_read_ok) {
            extra.state = adpp::DeviceHealth::STATE_FAULT;
            extra.message = "latest read failed; cached sample may be stale";
        } else {
            const auto age_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - device->sample.sampled_at).count();
            const bool stale = age_ms > stale_after_ms(state);
            extra.state = stale ? adpp::DeviceHealth::STATE_STALE : adpp::DeviceHealth::STATE_OK;
            extra.message = stale ? "sample is stale" : "ok";
        }
        return extra;
    }

    // Excluded devices surface on get_health (readiness() maps them to
    // failed_devices); restore their startup-identity metrics.
    for (const auto& excluded : state.excluded_devices) {
        if (excluded.spec.id == device_id) {
            m["excluded"] = "true";
            m["type"] = to_string(excluded.spec.type);
            m["address"] = format_i2c_address(excluded.spec.address);
            // Excluded devices are where transport counters are most
            // diagnostic: the startup probe that caused the exclusion already
            // accumulated io stats (bus NAKs vs identity mismatch).
            const i2c::IoStats io = runtime::io_stats_for(static_cast<uint8_t>(excluded.spec.address));
            m["io_ok"] = std::to_string(io.ok);
            m["io_failed"] = std::to_string(io.failed);
            m["io_retried_attempts"] = std::to_string(io.retried_attempts);
            break;
        }
    }
    return extra;
}

sdk::ProviderHealthExtra EzoProviderRuntime::provider_health() const {
    // ezo#88 Part 1: restore ezo's pre-migration provider aggregate metrics from
    // ONE snapshot. The SDK adds the fixed lifecycle keys (which win on collision).
    const runtime::RuntimeState state = runtime::snapshot();
    sdk::ProviderHealthExtra extra;
    auto& m = extra.metrics;

    uint64_t call_success_total = 0;
    uint64_t call_failure_total = 0;
    for (const auto& device : state.active_devices) {
        call_success_total += device.call_success_count;
        call_failure_total += device.call_failure_count;
    }

    m["configured_devices"] = std::to_string(state.config.devices.size());
    m["active_devices"] = std::to_string(state.active_devices.size());
    m["excluded_devices"] = std::to_string(state.excluded_devices.size());
    m["call_success_total"] = std::to_string(call_success_total);
    m["call_failure_total"] = std::to_string(call_failure_total);
    m["bus_path"] = state.config.bus_path;
    m["i2c_executor_running"] = state.i2c_executor_running ? "true" : "false";
    m["i2c_queue_depth"] = std::to_string(state.i2c_metrics.queue_depth);
    m["i2c_jobs_submitted"] = std::to_string(state.i2c_metrics.submitted);
    m["i2c_jobs_started"] = std::to_string(state.i2c_metrics.started);
    m["i2c_jobs_succeeded"] = std::to_string(state.i2c_metrics.succeeded);
    m["i2c_jobs_failed"] = std::to_string(state.i2c_metrics.failed);
    m["i2c_jobs_timed_out"] = std::to_string(state.i2c_metrics.timed_out);
    m["i2c_jobs_cancelled"] = std::to_string(state.i2c_metrics.cancelled);
    if (!state.i2c_status_message.empty()) {
        m["i2c_status"] = state.i2c_status_message;
    }
    if (!state.i2c_metrics.last_error.empty()) {
        m["i2c_last_error"] = state.i2c_metrics.last_error;
    }
    for (const auto& excluded : state.excluded_devices) {
        m["excluded_reason." + excluded.spec.id] = excluded.reason;
    }

    // Escalate-only: report DEGRADED when the I2C executor has stopped, a state
    // the startup readiness report cannot express (it may show zero failures).
    if (!state.i2c_executor_running) {
        extra.state = adpp::ProviderHealth::STATE_DEGRADED;
        // Name the cause when startup never ran the executor because the host
        // cannot serve the bus.
        extra.message = sdk::host_check::exit_code(state.host_requirements) != 0 ? state.startup_message
                                                                                 : "i2c executor is not running";
    }
    return extra;
}

std::vector<std::string> EzoProviderRuntime::list_device_ids() const {
    const runtime::RuntimeState state = runtime::snapshot();
    std::vector<std::string> ids;
    ids.reserve(state.active_devices.size());
    for (const auto& device : state.active_devices) {
        ids.push_back(device.spec.id);
    }
    return ids;
}

bool EzoProviderRuntime::has_device(const std::string& device_id) const {
    const runtime::RuntimeState state = runtime::snapshot();
    return find_device(state, device_id) != nullptr;
}

adpp::Device EzoProviderRuntime::device_info(const std::string& device_id) const {
    const runtime::RuntimeState state = runtime::snapshot();
    const runtime::ActiveDevice* device = find_device(state, device_id);
    return device == nullptr ? adpp::Device{} : device->descriptor;
}

adpp::CapabilitySet EzoProviderRuntime::capabilities(const std::string& device_id) const {
    const runtime::RuntimeState state = runtime::snapshot();
    const runtime::ActiveDevice* device = find_device(state, device_id);
    return device == nullptr ? adpp::CapabilitySet{} : device->capabilities;
}

sdk::AdapterReadResult EzoProviderRuntime::read(const std::string& device_id,
                                                const std::vector<std::string>& signal_ids) {
    runtime::RuntimeState state = runtime::snapshot();
    const runtime::ActiveDevice* device = find_device(state, device_id);
    if (device == nullptr) {
        return {false, Status::CODE_NOT_FOUND, "unknown device_id", {}};
    }

    // [§7.2] An empty signal_ids returns the curated default set (the SDK passes
    // the empty vector straight through; the provider owns the expansion).
    std::vector<std::string> requested_signal_ids;
    if (signal_ids.empty()) {
        requested_signal_ids = device->default_signal_ids;
    } else {
        requested_signal_ids = signal_ids;
    }

    std::vector<size_t> requested_signal_indexes;
    requested_signal_indexes.reserve(requested_signal_ids.size());
    for (const std::string& signal_id : requested_signal_ids) {
        const int index = find_signal_index(*device, signal_id);
        if (index < 0) {
            return {false, Status::CODE_NOT_FOUND, "unknown signal_id '" + signal_id + "'", {}};
        }
        requested_signal_indexes.push_back(static_cast<size_t>(index));
    }

    // Age-based refresh only (the SDK applies the caller's min_timestamp post-hoc
    // via apply_min_timestamp -> QUALITY_STALE; ezo no longer proactively re-reads
    // hardware to chase a caller's freshness hint).
    bool needs_refresh = !device->sample.has_sample;
    if (!needs_refresh) {
        const auto now = std::chrono::system_clock::now();
        const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - device->sample.sampled_at);
        // Reuse window, not a cadence: never go back to the bus more often than
        // one transaction takes. Sizing this from the refresh interval instead
        // would let a poll land inside the window and be served a cached sample,
        // halving the effective rate.
        if (age_ms.count() > runtime::query_latency_ms(state.config)) {
            needs_refresh = true;
        }
    }

    if (needs_refresh) {
        const i2c::Status refresh_status = runtime::refresh_device_sample(device_id);
        state = runtime::snapshot();
        device = find_device(state, device_id);
        if (!refresh_status.is_ok()) {
            logging::warning("read_signals refresh failed for '" + device_id + "': " + refresh_status.message);
            if (device == nullptr || !device->sample.has_sample) {
                return {false, map_i2c_status_code(refresh_status.code), refresh_status.message, {}};
            }
        } else if (device == nullptr) {
            return {false, Status::CODE_NOT_FOUND, "unknown device_id", {}};
        }
    }

    if (!device->sample.has_sample) {
        return {false, Status::CODE_UNAVAILABLE, "no sample available", {}};
    }

    sdk::AdapterReadResult result;
    result.ok = true;
    result.error_code = Status::CODE_OK;
    result.values.reserve(requested_signal_indexes.size());
    for (const size_t signal_index : requested_signal_indexes) {
        populate_signal_value(state, *device, signal_index, &result.values.emplace_back());
    }
    return result;
}

sdk::AdapterCallResult EzoProviderRuntime::call(const std::string& device_id, uint32_t function_id,
                                                const sdk::ValueMap& args) {
    const runtime::RuntimeState state = runtime::snapshot();
    const runtime::ActiveDevice* device = find_device(state, device_id);
    if (device == nullptr) {
        return sdk::call_not_found("unknown device_id");
    }

    const FunctionSpec* function_spec = find_function_by_id(*device, function_id);
    if (function_spec == nullptr) {
        return sdk::call_not_found("unknown function_id");
    }

    ControlArgs control_args;
    if (const auto arg_error = validate_call_args(function_id, device->spec.type, args, &control_args)) {
        runtime::record_call_result(device_id, function_spec->name(), false, arg_error->error_message);
        return *arg_error;
    }

    if (function_id == runtime::kFunctionCalibrate && device->spec.type == EzoDeviceType::Do) {
        const devices::Compensation& set = device->compensation_set;
        const devices::Compensation& held = device->compensation_read.values;
        control_args.restore = devices::Compensation{set.temperature_c ? set.temperature_c : held.temperature_c,
                                                     set.salinity_us_cm ? set.salinity_us_cm : held.salinity_us_cm,
                                                     set.pressure_kpa ? set.pressure_kpa : held.pressure_kpa};
    }

    // The SDK call() carries no caller deadline; execute_safe_call sizes one from
    // the provider's configured timeout and the command's own wait.
    const sdk::AdapterCallResult result =
        execute_safe_call(*device, function_id, control_args, state.config.timeout_ms);
    // Compensation the call set or touched is read back, so the signals show
    // what the probe holds, whether the call succeeded or not (#146).
    if (function_id == runtime::kFunctionSetCompensation ||
        (function_id == runtime::kFunctionCalibrate && device->spec.type == EzoDeviceType::Do)) {
        if (result.ok && function_id == runtime::kFunctionSetCompensation) {
            runtime::remember_compensation(device_id, control_args.compensation);
        }
        const i2c::Status check = runtime::check_compensation(device_id);
        if (!check.is_ok()) {
            logging::warning("compensation read after '" + function_spec->name() + "' failed for device '" + device_id +
                             "': " + check.message);
        }
    }
    if (!result.ok) {
        runtime::record_call_result(device_id, function_spec->name(), false, result.error_message);
        logging::warning("call failed for device '" + device_id + "' function '" + function_spec->name() +
                         "': " + result.error_message);
        return result;
    }

    runtime::record_call_result(device_id, function_spec->name(), true, "");
    // A calibration changes the level the device reports; read it now so the
    // next read shows it, not the level from before (#145). The call itself
    // succeeded, so a failed read leaves the level unknown, not the call failed.
    if (function_id == runtime::kFunctionCalibrate || function_id == runtime::kFunctionClearCalibration) {
        const i2c::Status level_status = runtime::refresh_calibration_level(device_id);
        if (!level_status.is_ok()) {
            logging::warning("calibration-level read after '" + function_spec->name() + "' failed for device '" +
                             device_id + "': " + level_status.message);
        }
    }
    return result;
}

std::optional<uint32_t> EzoProviderRuntime::resolve_function_id(const std::string& device_id,
                                                                const std::string& function_name) const {
    const runtime::RuntimeState state = runtime::snapshot();
    const runtime::ActiveDevice* device = find_device(state, device_id);
    if (device == nullptr) {
        return std::nullopt;
    }
    const FunctionSpec* function_spec = find_function_by_name(*device, function_name);
    if (function_spec == nullptr) {
        return std::nullopt;
    }
    return function_spec->function_id();
}

}  // namespace anolis_provider_ezo
