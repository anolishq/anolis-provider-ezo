/**
 * @file runtime_state.cpp
 * @brief Implementation of the provider's process-wide runtime state and
 * startup probes.
 *
 * Startup is intentionally strict but partial-ready: every configured device is
 * identity-checked, mismatches are excluded with diagnostics, and healthy
 * devices still become active behind one serialized I2C executor.
 */

#include "core/runtime_state.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "anolis/provider_sdk/claims.hpp"
#include "anolis/provider_sdk/i2c/claims.hpp"
#include "anolis/provider_sdk/i2c/fault_injecting_i2c_bus.hpp"
#include "anolis/provider_sdk/i2c/linux_i2c_bus.hpp"
#include "core/host_check.hpp"
#include "devices/common/device_adapter.hpp"
#include "devices/common/sample_helpers.hpp"
#include "i2c/ezo_canned_bus.hpp"
#include "i2c/ezo_i2c_bridge.hpp"
#include "i2c/noop_i2c_bus.hpp"
#include "logging/logger.hpp"

extern "C" {
// Per-family read headers (ezo_ph.h, ezo_ec.h, …) now live in the per-family
// adapter modules; runtime_state only needs control + product identity.
#include "ezo_control.h"
#include "ezo_product.h"
}

namespace anolis_provider_ezo::runtime {
namespace {

std::mutex g_mutex;
RuntimeState g_state;
std::shared_ptr<i2c::BusExecutor> g_executor;

constexpr int kMinQueryLatencyMs = 50;
constexpr int kMinSampleIntervalMs = 50;
constexpr int kMinStaleAfterMs = 500;
// Consecutive over-bound gaps before the cadence warning fires. Three is long
// enough that a foreign device's RPC timeout cannot burn the latch, short
// enough that a genuinely misdeclared interval is named within seconds.
constexpr uint32_t kCadenceLagStreak = 3;

using ArgSpec = anolis::deviceprovider::v1::ArgSpec;
using FunctionSpec = anolis::deviceprovider::v1::FunctionSpec;
constexpr auto kValueTypeBool = anolis::deviceprovider::v1::VALUE_TYPE_BOOL;
constexpr auto kValueTypeDouble = anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE;
constexpr auto kValueTypeString = anolis::deviceprovider::v1::VALUE_TYPE_STRING;
constexpr auto kCategoryConfig = anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG;

// Per-family signal tables, read/mock logic, and EZO error/timing helpers now
// live in the device-adapter modules (src/devices/). Pull the shared helpers
// that retained runtime code still calls into this scope.
using devices::make_status;
using devices::SignalDefinition;
using devices::status_from_ezo_result;

bool has_prefix(const std::string &value, const std::string &prefix) { return value.rfind(prefix, 0) == 0; }

bool is_mock_mode(const ProviderConfig &config) { return has_prefix(config.bus_path, "mock://"); }

ezo_product_id_t expected_product_for_type(EzoDeviceType type) { return devices::adapter_for(type).expected_product; }

const char *type_id_for_device(EzoDeviceType type) { return devices::adapter_for(type).type_id; }

const SignalDefinition *signal_definitions_for_type(EzoDeviceType type, size_t *count_out) {
    const devices::DeviceAdapter &adapter = devices::adapter_for(type);
    if (count_out != nullptr) {
        *count_out = adapter.signal_count;
    }
    return adapter.signals;
}

FunctionSpec *add_function_spec(anolis::deviceprovider::v1::CapabilitySet &caps, uint32_t function_id, const char *name,
                                const char *description, anolis::deviceprovider::v1::FunctionPolicy_Category category,
                                bool idempotent) {
    FunctionSpec *function = caps.add_functions();
    function->set_function_id(function_id);
    function->set_name(name);
    function->set_description(description);
    function->mutable_policy()->set_category(category);
    function->mutable_policy()->set_is_idempotent(idempotent);
    function->mutable_policy()->set_requires_lease(false);
    function->mutable_policy()->set_safety_profile("safe_v1");
    return function;
}

ArgSpec *add_arg_spec(FunctionSpec *function, const char *name, anolis::deviceprovider::v1::ValueType type,
                      const char *description, bool required) {
    if (function == nullptr) {
        return nullptr;
    }

    ArgSpec *arg = function->add_args();
    arg->set_name(name);
    arg->set_type(type);
    arg->set_description(description);
    arg->set_required(required);
    return arg;
}

void add_result_spec(FunctionSpec *function, const char *name, anolis::deviceprovider::v1::ValueType type,
                     const char *description) {
    if (function == nullptr) {
        return;
    }

    ArgSpec *result = function->add_results();
    result->set_name(name);
    result->set_type(type);
    result->set_description(description);
    result->set_required(true);
}

void add_safe_function_specs(anolis::deviceprovider::v1::CapabilitySet &caps) {
    FunctionSpec *find_fn = add_function_spec(caps, kFunctionFind, "find",
                                              "Blink the device LED to help identify physical hardware on the bus.",
                                              kCategoryConfig, false);
    add_result_spec(find_fn, "accepted", kValueTypeBool, "true when the device accepts the command");

    FunctionSpec *set_led_fn = add_function_spec(caps, kFunctionSetLed, "set_led",
                                                 "Enable or disable the device status LED.", kCategoryConfig, true);
    add_arg_spec(set_led_fn, "enabled", kValueTypeBool, "LED state (true=on, false=off)", true);
    add_result_spec(set_led_fn, "enabled", kValueTypeBool, "Echoed requested LED state");
    add_result_spec(set_led_fn, "accepted", kValueTypeBool, "true when the device accepts the command");

    FunctionSpec *sleep_fn = add_function_spec(caps, kFunctionSleep, "sleep",
                                               "Put the device into low-power sleep mode.", kCategoryConfig, true);
    add_result_spec(sleep_fn, "accepted", kValueTypeBool,
                    "true when the command is sent; the device is not asked whether it accepted it");
}

// Calibration for the families a project runs today (#90). Both functions are
// MANUAL-only: runtime 0.6.0 and later refuse them in any other mode.
void add_calibration_function_specs(anolis::deviceprovider::v1::CapabilitySet &caps, EzoDeviceType type) {
    if (type != EzoDeviceType::Ph && type != EzoDeviceType::Do) {
        return;
    }

    FunctionSpec *calibrate_fn =
        add_function_spec(caps, kFunctionCalibrate, "calibrate",
                          type == EzoDeviceType::Ph
                              ? "Calibrate one point with the probe in a reference solution. Do mid first: it clears "
                                "the low and high points."
                              : "Calibrate one point: atmospheric with the probe in air, or zero in a zero-oxygen "
                                "solution. For two points, do zero first.",
                          kCategoryConfig, false);
    calibrate_fn->mutable_policy()->add_allowed_modes("MANUAL");
    ArgSpec *point = add_arg_spec(calibrate_fn, "point", kValueTypeString, "Calibration point", true);
    if (type == EzoDeviceType::Ph) {
        point->add_allowed_values("mid");
        point->add_allowed_values("low");
        point->add_allowed_values("high");
        ArgSpec *reference = add_arg_spec(calibrate_fn, "reference_ph", kValueTypeDouble,
                                          "pH of the reference solution, as printed on it", true);
        reference->set_unit("pH");
        reference->set_min_double(0.0);
        reference->set_max_double(14.0);
    } else {
        point->add_allowed_values("atmospheric");
        point->add_allowed_values("zero");
    }
    add_result_spec(calibrate_fn, "accepted", kValueTypeBool, "true when the device accepts the calibration");

    FunctionSpec *clear_fn = add_function_spec(caps, kFunctionClearCalibration, "clear_calibration",
                                               "Delete all calibration data on the device.", kCategoryConfig, false);
    clear_fn->mutable_policy()->add_allowed_modes("MANUAL");
    add_result_spec(clear_fn, "accepted", kValueTypeBool, "true when the device accepts the command");
}

ArgSpec *add_bounded_double_arg(FunctionSpec *function, const char *name, const char *description, const char *unit,
                                double min, double max, bool required) {
    ArgSpec *arg = add_arg_spec(function, name, kValueTypeDouble, description, required);
    arg->set_unit(unit);
    arg->set_min_double(min);
    arg->set_max_double(max);
    return arg;
}

// Compensation (#146). Not MANUAL-only: an automation sets it from a run's
// parameters. Temperature is required, as the value that changes run to run;
// salinity and pressure are sent when given and otherwise stay as they are.
void add_compensation_function_specs(anolis::deviceprovider::v1::CapabilitySet &caps, EzoDeviceType type) {
    if (type != EzoDeviceType::Ph && type != EzoDeviceType::Do) {
        return;
    }
    const bool ph = type == EzoDeviceType::Ph;
    FunctionSpec *fn = add_function_spec(
        caps, kFunctionSetCompensation, "set_compensation",
        ph ? "Set the temperature the probe compensates its readings for. The probe forgets it when it loses power; "
             "the provider sends it again when it finds it lost."
           : "Set the temperature, and optionally the salinity and pressure, the probe compensates its readings for. "
             "The probe forgets them when it loses power; the provider sends them again when it finds them lost.",
        kCategoryConfig, true);
    add_bounded_double_arg(fn, "temperature_c", "Temperature of the solution", "C", devices::kMinTemperatureC,
                           devices::kMaxTemperatureC, true);
    if (!ph) {
        add_bounded_double_arg(fn, "salinity_us_cm", "Salinity of the solution, as conductivity", "uS/cm",
                               devices::kMinSalinityUsCm, devices::kMaxSalinityUsCm, false);
        add_bounded_double_arg(fn, "pressure_kpa", "Atmospheric pressure", "kPa", devices::kMinPressureKpa,
                               devices::kMaxPressureKpa, false);
    }
    add_result_spec(fn, "accepted", kValueTypeBool, "true when the device accepts every value sent");
}

std::unique_ptr<i2c::I2cBus> make_bus(const ProviderConfig &config) {
    if (is_mock_mode(config)) {
        // Mock runs the real driver command/parse path against a canned EZO
        // device on the bus. A fault spec on the mock:// query wraps it in the
        // fault-injecting decorator (anolishq/anolis#99); with no spec it is a
        // pass-through so plain mock:// stays a clean, fault-free device.
        auto [path, query] = anolis::provider_sdk::i2c::split_bus_query(config.bus_path);
        auto canned = std::make_unique<i2c::EzoCannedBus>(path, i2c::CannedOptions::parse(query));
        const auto spec = anolis::provider_sdk::i2c::FaultSpec::parse(query);
        if (spec.any()) {
            return std::make_unique<anolis::provider_sdk::i2c::FaultInjectingI2cBus>(std::move(canned), spec);
        }
        return canned;
    }

#if defined(__linux__)
    return std::make_unique<anolis::provider_sdk::i2c::LinuxI2cBus>(config.bus_path, config.retry_count);
#else
    // Non-Linux hardware mode has no i2c-dev: a no-op bus that fails reads (no
    // faked data), matching the former NoopSession fallback.
    return std::make_unique<i2c::NoopI2cBus>(config.bus_path);
#endif
}

std::vector<ActiveDevice>::iterator find_active_device_unlocked(std::vector<ActiveDevice> &devices,
                                                                const std::string &device_id) {
    return std::find_if(devices.begin(), devices.end(),
                        [&device_id](const ActiveDevice &device) { return device.spec.id == device_id; });
}

anolis::deviceprovider::v1::CapabilitySet build_capabilities(const ProviderConfig &config, EzoDeviceType type) {
    anolis::deviceprovider::v1::CapabilitySet capabilities;
    size_t def_count = 0;
    const SignalDefinition *defs = signal_definitions_for_type(type, &def_count);
    for (size_t i = 0; i < def_count; ++i) {
        auto *signal = capabilities.add_signals();
        signal->set_signal_id(defs[i].signal_id);
        signal->set_name(defs[i].name);
        signal->set_description(defs[i].description);
        signal->set_value_type(anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE);
        signal->set_unit(defs[i].unit);
        signal->set_poll_hint_hz(1000.0 / static_cast<double>(sample_interval_ms(config)));
        signal->set_stale_after_ms(static_cast<uint32_t>(stale_after_ms(config)));
    }
    add_safe_function_specs(capabilities);
    add_calibration_function_specs(capabilities, type);
    add_compensation_function_specs(capabilities, type);
    return capabilities;
}

// [§7.2] The curated default signal set for a device type — the is_default
// signals, returned when ReadSignalsRequest.signal_ids is empty.
std::vector<std::string> default_signal_ids_for_type(EzoDeviceType type) {
    size_t count = 0;
    const SignalDefinition *defs = signal_definitions_for_type(type, &count);
    std::vector<std::string> ids;
    for (size_t i = 0; i < count; ++i) {
        if (defs[i].is_default) {
            ids.emplace_back(defs[i].signal_id);
        }
    }
    return ids;
}

}  // namespace

anolis::deviceprovider::v1::Device build_descriptor(const ProviderConfig &config, const DeviceSpec &spec) {
    anolis::deviceprovider::v1::Device descriptor;
    const std::string formatted_address = format_i2c_address(spec.address);
    descriptor.set_device_id(spec.id);
    descriptor.set_provider_name("anolis-provider-ezo");
    descriptor.set_type_id(type_id_for_device(spec.type));
    descriptor.set_type_version("1");
    descriptor.set_label(spec.label.empty() ? spec.id : spec.label);
    descriptor.set_address(formatted_address);
    // The bus address this device owns, as opaque claims the runtime checks
    // for uniqueness across providers (anolis#318); the SDK spells the keys so
    // every provider on the bus agrees. claim_keys adds the key for the
    // resolved bus path when it differs, so two names for one adapter collide
    // (ezo#165).
    for (const auto &key :
         anolis::provider_sdk::i2c::claim_keys(config.bus_path, static_cast<unsigned int>(spec.address))) {
        anolis::provider_sdk::add_claim(descriptor, key);
    }
    (*descriptor.mutable_tags())["configured_type"] = to_string(spec.type);
    return descriptor;
}

namespace {

i2c::Status probe_identity_real(i2c::BusExecutor &executor, const ProviderConfig &config, const DeviceSpec &spec,
                                ezo_device_info_t *info_out) {
    if (info_out == nullptr) {
        return make_status(i2c::StatusCode::InvalidArgument, "probe requires output info");
    }

    // The job owns its inputs and output: it can outlive this call (#138).
    auto info = std::make_shared<ezo_device_info_t>();
    const ezo_product_id_t expected_product = expected_product_for_type(spec.type);
    const auto address = static_cast<uint8_t>(spec.address);
    const int timeout_ms = std::max(config.timeout_ms, 2000);

    const i2c::Status status = executor.submit(
        "startup_probe:" + spec.id, std::chrono::milliseconds(timeout_ms),
        [info, expected_product, address](i2c::I2cBus &bus) {
            i2c::EzoDeviceBinding binding;
            i2c::Status bind_status = i2c::bind_ezo_i2c_device(bus, address, binding);
            if (!bind_status.is_ok()) {
                return bind_status;
            }

            ezo_timing_hint_t hint{};
            const ezo_result_t send_result = ezo_control_send_info_query_i2c(&binding.device, expected_product, &hint);
            if (send_result != EZO_OK) {
                return status_from_ezo_result(send_result, "send info query");
            }

            // Settle via the bus so mock (canned) is instant and real hardware sleeps.
            bus.delay_us(hint.wait_ms * 1000U);

            const ezo_result_t read_result = ezo_control_read_info_i2c(&binding.device, info.get());
            if (read_result != EZO_OK) {
                return status_from_ezo_result(read_result, "read info response");
            }

            return i2c::Status::ok();
        });

    if (status.is_ok()) {
        *info_out = *info;
    }
    return status;
}

i2c::Status read_sample_from_bound_device(ezo_i2c_device_t *device, const DeviceSpec &spec,
                                          std::vector<SignalSample> *signals_out) {
    if (device == nullptr || signals_out == nullptr) {
        return make_status(i2c::StatusCode::InvalidArgument, "device sample read requires valid pointers");
    }
    return devices::adapter_for(spec.type).read_sample(device, *signals_out);
}

// The calibration level is read on demand, not each poll, so the cached value
// is written into its slot of every new sample (#145). A level never read, or
// whose last read failed, is unavailable rather than 0.
void apply_calibration_level(ActiveDevice &device) {
    const devices::DeviceAdapter &adapter = devices::adapter_for(device.spec.type);
    if (adapter.calibration_level_signal < 0) {
        return;
    }
    const auto index = static_cast<size_t>(adapter.calibration_level_signal);
    if (index >= device.sample.signals.size()) {
        return;
    }
    SignalSample &slot = device.sample.signals[index];
    if (device.calibration_level.has_value()) {
        slot.available = true;
        slot.has_value = true;
        slot.value = *device.calibration_level;
        slot.unavailable_reason.clear();
    } else {
        slot.available = false;
        slot.has_value = false;
        slot.unavailable_reason =
            device.calibration_level_error.empty() ? "calibration level not read yet" : device.calibration_level_error;
    }
}

// Like the calibration level, compensation is read on demand and written into
// every new sample (#146). A value never read, or whose last read failed, is
// unavailable rather than the default.
void apply_compensation(ActiveDevice &device) {
    const devices::DeviceAdapter &adapter = devices::adapter_for(device.spec.type);
    auto fill = [&device](int signal, const std::optional<double> &value, const std::string &missing) {
        if (signal < 0 || static_cast<size_t>(signal) >= device.sample.signals.size()) {
            return;
        }
        if (value) {
            devices::set_signal_value(device.sample.signals, static_cast<size_t>(signal), *value);
        } else {
            devices::set_signal_unavailable(device.sample.signals, static_cast<size_t>(signal), missing);
        }
    };
    const std::string unknown =
        device.compensation_error.empty() ? "compensation not read yet" : device.compensation_error;
    const devices::CompensationReading &read = device.compensation_read;
    fill(adapter.temperature_compensation_signal, read.values.temperature_c, unknown);
    fill(adapter.salinity_compensation_signal, read.values.salinity_us_cm,
         read.salinity_unavailable.empty() ? unknown : read.salinity_unavailable);
    fill(adapter.pressure_compensation_signal, read.values.pressure_kpa, unknown);
}

// A value the probe still holds can read back rounded: to one decimal for
// temperature and pressure, to a whole number for salinity. Anything further
// off is a value it has lost. Too tight, and every check would send it again.
constexpr double kTemperatureTolerance = 0.06;
constexpr double kSalinityTolerance = 1.0;
constexpr double kPressureTolerance = 0.06;

bool holds(const std::optional<double> &set, const std::optional<double> &read, double tolerance) {
    return !set || (read && std::abs(*set - *read) <= tolerance);
}

bool holds_all(const devices::Compensation &set, const devices::Compensation &read) {
    return holds(set.temperature_c, read.temperature_c, kTemperatureTolerance) &&
           holds(set.salinity_us_cm, read.salinity_us_cm, kSalinityTolerance) &&
           holds(set.pressure_kpa, read.pressure_kpa, kPressureTolerance);
}

// The compensation values a family takes, in the order they are checked.
std::vector<devices::CompensationField> compensation_fields(const devices::DeviceAdapter &adapter) {
    std::vector<devices::CompensationField> fields;
    if (adapter.temperature_compensation_signal >= 0) {
        fields.push_back(devices::CompensationField::Temperature);
    }
    if (adapter.salinity_compensation_signal >= 0) {
        fields.push_back(devices::CompensationField::Salinity);
    }
    if (adapter.pressure_compensation_signal >= 0) {
        fields.push_back(devices::CompensationField::Pressure);
    }
    return fields;
}

// The compensation value to check after this good sample of `device`, if any,
// planning the next one. The runtime's poll waits for the query, so a check
// reads one value (#190), and waits until as many samples as there are devices
// were taken since the last check, which keeps two off one poll. Each value has its turn once in
// kCompensationCheckEvery samples; a check that has waited as long again goes
// ahead, so that many probes cannot hold each other's off.
std::optional<devices::CompensationField> take_compensation_turn(RuntimeState &state, ActiveDevice &device) {
    const std::vector<devices::CompensationField> fields = compensation_fields(devices::adapter_for(device.spec.type));
    if (fields.empty()) {
        return std::nullopt;
    }
    const uint64_t step = kCompensationCheckEvery / fields.size();
    const uint64_t count = device.sample.success_count;
    if (device.compensation_due_at == 0) {
        device.compensation_due_at = step;
    }
    if (count < device.compensation_due_at) {
        return std::nullopt;
    }
    if (state.samples_since_compensation_check < state.active_devices.size() &&
        count < device.compensation_due_at + kCompensationCheckEvery) {
        return std::nullopt;
    }
    const devices::CompensationField field = fields[device.compensation_next_field % fields.size()];
    ++device.compensation_next_field;
    device.compensation_due_at = std::max(device.compensation_due_at + step, count + 1);
    state.samples_since_compensation_check = 0;
    return field;
}

std::string build_startup_message(const RuntimeState &state) {
    std::ostringstream out;
    out << "startup complete: active=" << state.active_devices.size() << ", excluded=" << state.excluded_devices.size()
        << ", configured=" << state.config.devices.size();
    if (!state.i2c_status_message.empty()) {
        out << ", i2c=" << state.i2c_status_message;
    }
    return out.str();
}

}  // namespace

int query_latency_ms(const ProviderConfig &config) {
    return std::max(config.query_delay_us / 1000, kMinQueryLatencyMs);
}

int sample_interval_ms(const ProviderConfig &config) {
    return std::max(config.sample_interval_ms, kMinSampleIntervalMs);
}

int stale_after_ms(const ProviderConfig &config) {
    // Three refresh intervals: two may be missed before a sample is called
    // stale. Derived from the declared cadence, never from query_delay_us —
    // that is a transaction latency, and using it here declared samples stale
    // after 900 ms while they were only refreshed every 2500 ms, so healthy
    // probes flapped OK<->STALE roughly once a second forever (ezo#114).
    //
    // Widened to 64-bit before the multiply: at int width, a cadence above
    // INT_MAX/3 wraps negative and the bound collapses to the floor — which is
    // the original bug (bound shorter than cadence) reappearing at the top of
    // the range. The schema caps the field far below that; this is the backstop
    // for a value set in code.
    const int64_t bound = std::max<int64_t>(static_cast<int64_t>(sample_interval_ms(config)) * 3, kMinStaleAfterMs);
    return static_cast<int>(std::min<int64_t>(bound, std::numeric_limits<int>::max()));
}

void shutdown() {
    std::shared_ptr<i2c::BusExecutor> executor;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        executor = std::move(g_executor);
        g_state.i2c_executor_running = false;
    }
    if (executor) {
        executor->stop();
    }
}

// GCC 15 at -O3 reports a default-constructed RuntimeState's strings as
// maybe-uninitialized here, a false positive (every member has a default)
// that -Werror makes a build failure; reshaping the assignment moves the
// report, not removes it. GCC only.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
void reset() {
    shutdown();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state = RuntimeState{};
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

void initialize(const ProviderConfig &config) {
    reset();

    // The cached sample may be reused for one transaction's worth of time; if
    // that window reaches the declared cadence, a poll can land inside it and be
    // served the cache instead of a fresh read — halving the effective rate and
    // pushing samples back over the freshness bound. Same failure as ezo#114,
    // reached from the other side, so say so rather than letting it be silent.
    if (query_latency_ms(config) >= sample_interval_ms(config)) {
        logging::warning(std::format(
            "hardware.query_delay_us ({} us) implies a {} ms cache-reuse window, which is not shorter than the "
            "{} ms hardware.sample_interval_ms; samples may be served from cache and reported stale",
            config.query_delay_us, query_latency_ms(config), config.sample_interval_ms));
    }

    RuntimeState state;
    state.config = config;
    state.started_at = std::chrono::system_clock::now();
    state.ready = false;

    // Check what the bus needs from the host before touching it (executable
    // profile v1 §6). An unmet requirement leaves the provider up and not ready,
    // with every configured device excluded for that reason.
    state.host_requirements = check_host(config);
    if (anolis::provider_sdk::host_check::exit_code(state.host_requirements) != 0) {
        state.startup_message = "host requirements unmet: " + summarize_unmet(state.host_requirements);
        state.i2c_status_message = state.startup_message;
        for (const DeviceSpec &spec : config.devices) {
            state.excluded_devices.push_back(ExcludedDevice{spec, state.startup_message});
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = std::move(state);
        return;
    }

    auto executor = std::make_shared<i2c::BusExecutor>(make_bus(config));
    const i2c::Status start_status = executor->start();

    state.i2c_executor_running = start_status.is_ok();
    state.i2c_status_message = start_status.message;
    state.i2c_metrics = executor->snapshot_metrics();
    if (!start_status.is_ok()) {
        state.startup_message = "startup failed to initialize I2C executor: " + start_status.message;
        // Like an unmet host requirement, a bus that will not open excludes
        // every configured device with the reason, so readiness and health
        // count the same failures (#139).
        for (const DeviceSpec &spec : config.devices) {
            state.excluded_devices.push_back(ExcludedDevice{spec, state.startup_message});
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = std::move(state);
        return;
    }

    // Device activation is all-or-some, not all-or-nothing. Each configured
    // device is probed independently so one bad address or family mismatch does
    // not hide the healthy devices on the same bus.
    // Identity is probed through the bus for both real and mock modes — in mock
    // the canned bus answers the driver's "i" query, so there is no separate
    // above-the-bus synthesis path.
    for (const DeviceSpec &spec : config.devices) {
        ezo_device_info_t info{};
        const i2c::Status probe_status = probe_identity_real(*executor, config, spec, &info);

        if (!probe_status.is_ok()) {
            state.excluded_devices.push_back(ExcludedDevice{spec, probe_status.message});
            continue;
        }

        const ezo_product_id_t expected_product = expected_product_for_type(spec.type);
        if (info.product_id != expected_product) {
            std::string actual = "unknown";
            if (const ezo_product_metadata_t *meta = ezo_product_get_metadata(info.product_id)) {
                actual = meta->family_name;
            }

            std::string expected = to_string(spec.type);
            state.excluded_devices.push_back(
                ExcludedDevice{spec, std::format("type mismatch: configured {}, detected {}", expected, actual)});
            continue;
        }

        ActiveDevice device;
        device.spec = spec;
        try {
            device.descriptor = build_descriptor(config, spec);
        } catch (const std::invalid_argument &e) {
            // The claim key refuses the bus path (whitespace, or a symlink that
            // resolves to a name with whitespace): exclude the device with
            // why, as any other startup failure, not end the provider (#137).
            state.excluded_devices.push_back(ExcludedDevice{spec, e.what()});
            continue;
        }
        device.capabilities = build_capabilities(config, spec.type);
        device.default_signal_ids = default_signal_ids_for_type(spec.type);
        device.startup_product_code = info.product_code;
        device.startup_firmware_version = info.firmware_version;
        device.sample.signals.resize(static_cast<size_t>(device.capabilities.signals_size()));
        (*device.descriptor.mutable_tags())["ezo_product_code"] = device.startup_product_code;
        (*device.descriptor.mutable_tags())["ezo_firmware"] = device.startup_firmware_version;
        state.active_devices.push_back(std::move(device));
    }

    state.ready = !state.active_devices.empty();
    if (state.ready) {
        state.ready_at = std::chrono::system_clock::now();
        if (state.i2c_status_message.empty()) {
            state.i2c_status_message = "ok";
        }
    }
    state.startup_message = build_startup_message(state);

    std::vector<std::string> active_ids;
    active_ids.reserve(state.active_devices.size());
    for (const ActiveDevice &device : state.active_devices) {
        active_ids.push_back(device.spec.id);
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = std::move(state);
        g_executor = std::move(executor);
    }

    for (const std::string &device_id : active_ids) {
        const i2c::Status refresh_status = refresh_device_sample(device_id);
        if (!refresh_status.is_ok()) {
            logging::warning(
                std::format("startup sample failed for device '{}': {}", device_id, refresh_status.message));
        }
        const i2c::Status level_status = refresh_calibration_level(device_id);
        if (!level_status.is_ok()) {
            logging::warning(std::format("startup calibration-level read failed for device '{}': {}", device_id,
                                         level_status.message));
        }
        const i2c::Status compensation_status = check_compensation(device_id);
        if (!compensation_status.is_ok()) {
            logging::warning(std::format("startup compensation read failed for device '{}': {}", device_id,
                                         compensation_status.message));
        }
    }
}

RuntimeState snapshot() {
    // NOTE: this deep-copies the full RuntimeState (active_devices' proto
    // capabilities + sample vectors) under the global mutex per call. The
    // targeted shrink is deferred to the Wave-5 ezo->SDK migration, which
    // reworks this runtime anyway (see anolishq/anolis-protocol#44); the I2C
    // round-trip dominates the read path, so the copy is not the bottleneck.
    std::lock_guard<std::mutex> lock(g_mutex);
    RuntimeState copy = g_state;
    if (g_executor) {
        copy.i2c_executor_running = g_executor->is_running();
        copy.i2c_metrics = g_executor->snapshot_metrics();
        if (copy.i2c_metrics.last_error.empty()) {
            if (copy.i2c_status_message.empty()) {
                copy.i2c_status_message = "ok";
            }
        } else {
            copy.i2c_status_message = copy.i2c_metrics.last_error;
        }
    }
    return copy;
}

i2c::IoStats io_stats_for(uint8_t address) {
    std::shared_ptr<i2c::BusExecutor> executor;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        executor = g_executor;
    }
    if (!executor) {
        return i2c::IoStats{};
    }
    // Fetch the bus once (each bus() call takes the executor mutex). The
    // shared_ptr keeps the executor and its owned bus alive for the read; the
    // stats accessor is internally synchronized.
    i2c::I2cBus *bus = executor->bus();
    return bus->io_stats_for(address);
}

i2c::Status submit_i2c_job(const std::string &job_name, std::chrono::milliseconds timeout, i2c::BusExecutor::Job job) {
    std::shared_ptr<i2c::BusExecutor> executor;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        executor = g_executor;
    }

    if (!executor) {
        return i2c::Status{
            i2c::StatusCode::Unavailable,
            "i2c executor is not running",
        };
    }

    return executor->submit(job_name, timeout, std::move(job));
}

i2c::Status refresh_device_sample(const std::string &device_id) {
    if (device_id.empty()) {
        return make_status(i2c::StatusCode::InvalidArgument, "device_id is required");
    }

    ProviderConfig config;
    DeviceSpec spec;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = find_active_device_unlocked(g_state.active_devices, device_id);
        if (it == g_state.active_devices.end()) {
            return make_status(i2c::StatusCode::NotFound, "unknown device_id");
        }
        config = g_state.config;
        spec = it->spec;
    }

    // The job owns its inputs and output: it can outlive this call (#138).
    auto new_signals = std::make_shared<std::vector<SignalSample>>();
    const int timeout_ms = std::max(config.timeout_ms, query_latency_ms(config) + 1500);
    // Sampling is funneled through the shared executor so reads, identity
    // queries, and safe control calls all share one bus-serialization point.
    i2c::Status status = submit_i2c_job(
        "sample:" + device_id, std::chrono::milliseconds(timeout_ms), [new_signals, spec](i2c::I2cBus &bus) {
            i2c::EzoDeviceBinding binding;
            i2c::Status bind_status = i2c::bind_ezo_i2c_device(bus, static_cast<uint8_t>(spec.address), binding);
            if (!bind_status.is_ok()) {
                return bind_status;
            }

            return read_sample_from_bound_device(&binding.device, spec, new_signals.get());
        });

    const auto now = std::chrono::system_clock::now();
    const auto now_steady = std::chrono::steady_clock::now();
    // Emitted after the lock is released: logging::write goes to unbuffered
    // cerr, so it is a write(2) on a pipe the runtime owns. Blocking on that
    // while holding g_mutex would stall every snapshot, health query and job
    // submission in the provider.
    std::string cadence_warning;
    std::optional<devices::CompensationField> check_field;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = find_active_device_unlocked(g_state.active_devices, device_id);
        if (it == g_state.active_devices.end()) {
            return make_status(i2c::StatusCode::NotFound, "unknown device_id");
        }

        ++g_state.samples_since_compensation_check;
        if (status.is_ok()) {
            // The provider cannot see its consumer's poll rate, so the only
            // evidence that hardware.sample_interval_ms is wrong is the gap
            // between two *consecutive successful* samples exceeding the bound
            // derived from it. Say so once per device rather than flapping
            // OK<->STALE in silence, which is how ezo#114 survived unnoticed.
            //
            // last_read_ok still describes the previous read here. Requiring it
            // matters: the failure branch below deliberately leaves the sample
            // stamps alone, so after any run of failed reads the next success
            // would otherwise measure a gap spanning the whole outage and
            // blame the cadence for a transport problem — advice that, followed,
            // would inflate the bound and blind real staleness detection.
            //
            // One over-bound gap proves nothing, either. The runtime polls every
            // provider and every device from a single serial loop, so one
            // unrelated device hitting its RPC timeout stretches this device's
            // gap with no read here failing and last_read_ok still true. The
            // bench has already recorded 4.5 s cycles against a 2.5 s nominal.
            // Warn only on a sustained run, and re-arm on any compliant gap —
            // a latch burned by a transient would suppress the real warning for
            // the life of the process, which is the failure this exists to end.
            if (it->sample.has_sample && it->sample.last_read_ok && !it->sample.stale_gap_warned) {
                const auto gap_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now_steady - it->sample.sampled_at_steady)
                        .count();
                const int bound_ms = stale_after_ms(config);
                if (gap_ms > bound_ms) {
                    ++it->sample.consecutive_lagging_gaps;
                    if (it->sample.consecutive_lagging_gaps >= kCadenceLagStreak) {
                        cadence_warning = std::format(
                            "device '{}' samples refreshed {} times running at ~{} ms, but are declared stale after "
                            "{} ms; raise hardware.sample_interval_ms (currently {} ms) to match the consumer's poll "
                            "interval",
                            device_id, it->sample.consecutive_lagging_gaps, gap_ms, bound_ms,
                            config.sample_interval_ms);
                        it->sample.stale_gap_warned = true;
                    }
                } else {
                    it->sample.consecutive_lagging_gaps = 0;
                }
            }
            it->sample.signals = std::move(*new_signals);
            apply_calibration_level(*it);
            apply_compensation(*it);
            it->sample.sampled_at = now;
            it->sample.sampled_at_steady = now_steady;
            it->sample.has_sample = true;
            it->sample.last_read_ok = true;
            it->sample.last_error.clear();
            ++it->sample.success_count;
            ++it->sample.sequence;
            check_field = take_compensation_turn(g_state, *it);
        } else {
            it->sample.last_read_ok = false;
            it->sample.last_error = status.message;
            ++it->sample.failure_count;
            // Break the streak too. The lag counter is only touched in the
            // success branch above, and the last_read_ok guard there skips the
            // whole block — including its reset — on the first success after a
            // failure. Without this, isolated over-bound gaps separated by
            // outages would accumulate and eventually latch the warning on
            // three unrelated transients: the exact failure the streak exists
            // to prevent, reached through the one path it did not cover.
            it->sample.consecutive_lagging_gaps = 0;
        }
    }
    if (!cadence_warning.empty()) {
        logging::warning(cadence_warning);
    }
    // A probe that lost power has lost its compensation and says nothing
    // about it, so the provider looks: each value about once a minute (#146).
    if (check_field) {
        const i2c::Status check = check_compensation(device_id, check_field);
        if (!check.is_ok()) {
            logging::warning(std::format("compensation check failed for device '{}': {}", device_id, check.message));
        }
    }
    return status;
}

i2c::Status refresh_calibration_level(const std::string &device_id) {
    ProviderConfig config;
    DeviceSpec spec;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = find_active_device_unlocked(g_state.active_devices, device_id);
        if (it == g_state.active_devices.end()) {
            return make_status(i2c::StatusCode::NotFound, "unknown device_id");
        }
        config = g_state.config;
        spec = it->spec;
    }
    const auto reader = devices::adapter_for(spec.type).read_calibration_level;
    if (reader == nullptr) {
        return i2c::Status::ok();
    }

    // The job owns its inputs and output: it can outlive this call (#138).
    auto level = std::make_shared<double>(0.0);
    const int timeout_ms = std::max(config.timeout_ms, query_latency_ms(config) + 1500);
    i2c::Status status = submit_i2c_job("calibration-level:" + device_id, std::chrono::milliseconds(timeout_ms),
                                        [level, spec, reader](i2c::I2cBus &bus) {
                                            i2c::EzoDeviceBinding binding;
                                            i2c::Status bind_status = i2c::bind_ezo_i2c_device(
                                                bus, static_cast<uint8_t>(spec.address), binding);
                                            if (!bind_status.is_ok()) {
                                                return bind_status;
                                            }
                                            return reader(&binding.device, level.get());
                                        });

    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = find_active_device_unlocked(g_state.active_devices, device_id);
    if (it == g_state.active_devices.end()) {
        return make_status(i2c::StatusCode::NotFound, "unknown device_id");
    }
    if (status.is_ok()) {
        it->calibration_level = *level;
        it->calibration_level_error.clear();
    } else {
        it->calibration_level.reset();
        it->calibration_level_error = "calibration level unknown: " + status.message;
    }
    apply_calibration_level(*it);
    return status;
}

i2c::Status check_compensation(const std::string &device_id, std::optional<devices::CompensationField> only) {
    const bool periodic = only.has_value();
    ProviderConfig config;
    DeviceSpec spec;
    devices::Compensation set;
    devices::CompensationReading last;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = find_active_device_unlocked(g_state.active_devices, device_id);
        if (it == g_state.active_devices.end()) {
            return make_status(i2c::StatusCode::NotFound, "unknown device_id");
        }
        config = g_state.config;
        spec = it->spec;
        set = it->compensation_set;
        last = it->compensation_read;
        if (it->compensation_check_all || last.values.empty()) {
            only.reset();
        }
    }
    const devices::DeviceAdapter &adapter = devices::adapter_for(spec.type);
    const auto reader = adapter.read_compensation;
    const auto writer = adapter.write_compensation;
    if (reader == nullptr || writer == nullptr) {
        return i2c::Status::ok();
    }

    // Read; if a set value is gone, send the set values and read them all
    // again. One job, so no other command lands between the read and the
    // re-send.
    struct Outcome {
        devices::CompensationReading reading;
        bool reapplied = false;
    };
    auto outcome = std::make_shared<Outcome>();
    const std::vector<devices::CompensationField> all = compensation_fields(adapter);
    const std::vector<devices::CompensationField> first = only ? std::vector{*only} : all;
    if (only) {
        outcome->reading = std::move(last);
    }
    // Up to nine commands: three queries, three sets and the three queries again.
    const int timeout_ms = std::max(config.timeout_ms, 9 * query_latency_ms(config) + 1500);
    i2c::Status status = submit_i2c_job(
        "compensation:" + device_id, std::chrono::milliseconds(timeout_ms),
        [outcome, spec, set, reader, writer, all, first](i2c::I2cBus &bus) {
            i2c::EzoDeviceBinding binding;
            i2c::Status bind_status = i2c::bind_ezo_i2c_device(bus, static_cast<uint8_t>(spec.address), binding);
            if (!bind_status.is_ok()) {
                return bind_status;
            }
            const auto read = [&](const std::vector<devices::CompensationField> &fields) {
                for (const devices::CompensationField field : fields) {
                    i2c::Status field_status = reader(&binding.device, field, &outcome->reading);
                    if (!field_status.is_ok()) {
                        return field_status;
                    }
                }
                return i2c::Status::ok();
            };
            i2c::Status read_status = read(first);
            if (!read_status.is_ok() || holds_all(set, outcome->reading.values)) {
                return read_status;
            }
            const i2c::Status write_status = writer(&binding.device, set);
            if (!write_status.is_ok()) {
                return make_status(write_status.code,
                                   "probe lost its compensation and sending it again failed: " + write_status.message);
            }
            outcome->reapplied = true;
            return read(all);
        });

    bool reapplied = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = find_active_device_unlocked(g_state.active_devices, device_id);
        if (it == g_state.active_devices.end()) {
            return make_status(i2c::StatusCode::NotFound, "unknown device_id");
        }
        if (status.is_ok()) {
            it->compensation_read = outcome->reading;
            it->compensation_error.clear();
        } else {
            it->compensation_read = devices::CompensationReading{};
            it->compensation_error = "compensation unknown: " + status.message;
        }
        if (outcome->reapplied) {
            ++it->compensation_reapplied_count;
            reapplied = true;
        }
        const bool wait = !status.is_ok() || reapplied;
        // A call in the middle of the wait does not end it, so the check after
        // it still reads every value.
        it->compensation_check_all = wait || (it->compensation_check_all && !periodic);
        if (wait) {
            // Leave the probe alone for the full round, as it may never answer
            // or never hold what it is sent. Every value then waited that long,
            // so the next check reads them all.
            it->compensation_due_at = it->sample.success_count + kCompensationCheckEvery;
        }
        apply_compensation(*it);
    }
    if (reapplied) {
        logging::warning(std::format(
            "device '{}' had lost its compensation, as after a power cut; sent the set values again", device_id));
    }
    return status;
}

void remember_compensation(const std::string &device_id, const devices::Compensation &values) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = find_active_device_unlocked(g_state.active_devices, device_id);
    if (it == g_state.active_devices.end()) {
        return;
    }
    devices::Compensation &set = it->compensation_set;
    if (values.temperature_c) {
        set.temperature_c = values.temperature_c;
    }
    if (values.salinity_us_cm) {
        set.salinity_us_cm = values.salinity_us_cm;
    }
    if (values.pressure_kpa) {
        set.pressure_kpa = values.pressure_kpa;
    }
}

void record_call_result(const std::string &device_id, const std::string &function_name, bool ok,
                        const std::string &message) {
    if (device_id.empty()) {
        return;
    }

    const auto now = std::chrono::system_clock::now();
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = find_active_device_unlocked(g_state.active_devices, device_id);
    if (it == g_state.active_devices.end()) {
        return;
    }

    it->has_last_call = true;
    it->last_call_ok = ok;
    it->last_call_function = function_name;
    it->last_call_at = now;

    if (ok) {
        it->last_call_error.clear();
        ++it->call_success_count;
    } else {
        it->last_call_error = message;
        ++it->call_failure_count;
    }
}

}  // namespace anolis_provider_ezo::runtime
