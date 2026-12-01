#include "config.hpp"

#include <charconv>
#include <concepts>
#include <format>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unordered_map>

namespace {

constexpr std::uint8_t MAX_CPU_COUNT = 128;
constexpr std::uint64_t MAX_MCO1_CONFIG_VALUE = std::uint64_t{1} << 32;

constexpr std::uint32_t MIN_MCO2_CONFIG_VALUE = std::uint32_t{1} << 6;
constexpr std::uint32_t MAX_MCO2_CONFIG_VALUE = std::uint32_t{1} << 16;

template <std::unsigned_integral T>
T parse_integer(std::string_view val) {
  T res{};

  const auto [ptr, err_code] = std::from_chars(val.data(), val.data() + val.size(), res);

  if (err_code != std::errc{} || ptr != val.data() + val.size()) {
    throw std::invalid_argument(std::format("Invalid {}-bit unsigned integer {}", sizeof(T) * 8, val));
  }

  return res;
}

template <std::unsigned_integral T>
void validate_range(std::string_view name, T val, T min, T max) {
  if (val < min || val > max) {
    throw std::out_of_range(std::format("{} must be between {} and {}, got {}", name, min, max, val));
  }
}

template <std::unsigned_integral T>
bool is_power_of_two(T val) {
  return val != 0 && (val & (val - 1)) == 0;
}

}  // namespace

namespace multitasking_os::config {

Config Config::load(const std::string& filename) {
  std::ifstream in(filename);

  if (!in) {
    throw std::runtime_error("Unable to open " + filename);
  }

  std::unordered_map<std::string, std::string> vals;

  std::string line;

  while (std::getline(in, line)) {
    std::istringstream in_stream(line);

    std::string key;
    std::string val;

    if (!(in_stream >> key)) {
      continue;
    }

    if (!(in_stream >> val)) {
      throw std::runtime_error("Missing value for configuration key " + key);
    }

    if (vals.contains(key)) {
      throw std::runtime_error("Duplicate configuration key " + key);
    }

    vals.emplace(key, val);
  }

  Config config;

  const auto read_config_int = [&]<std::unsigned_integral T>(std::string_view name, T fallback, T min, T max) {
    const auto entry = vals.find(std::string(name));

    if (entry == vals.end()) {
      return fallback;
    }

    const T val = parse_integer<T>(entry->second);

    validate_range<T>(name, val, min, max);

    return val;
  };

  // clang-format off
  config.num_cpu =
    read_config_int.template operator()<std::uint8_t>("num-cpu", config.num_cpu, 1, MAX_CPU_COUNT);
  config.quantum_cycles =
    read_config_int.template operator()<std::uint64_t>("quantum-cycles", config.quantum_cycles, 1, MAX_MCO1_CONFIG_VALUE);
  config.batch_process_freq =
    read_config_int.template operator()<std::uint64_t>("batch-process-freq", config.batch_process_freq, 1, MAX_MCO1_CONFIG_VALUE);
  config.min_ins =
    read_config_int.template operator()<std::uint64_t>("min-ins", config.min_ins, 1, MAX_MCO1_CONFIG_VALUE);
  config.max_ins =
    read_config_int.template operator()<std::uint64_t>("max-ins", config.max_ins, 1, MAX_MCO1_CONFIG_VALUE);
  config.delays_per_exec =
    read_config_int.template operator()<std::uint64_t>("delays-per-exec", config.delays_per_exec, 0, MAX_MCO1_CONFIG_VALUE);
  config.max_overall_mem =
    read_config_int.template operator()<std::uint32_t>("max-overall-mem", config.max_overall_mem, MIN_MCO2_CONFIG_VALUE, MAX_MCO2_CONFIG_VALUE);
  config.mem_per_frame =
    read_config_int.template operator()<std::uint32_t>("mem-per-frame", config.mem_per_frame, MIN_MCO2_CONFIG_VALUE, MAX_MCO2_CONFIG_VALUE);
  config.min_mem_per_proc =
    read_config_int.template operator()<std::uint32_t>("min-mem-per-proc", config.min_mem_per_proc, MIN_MCO2_CONFIG_VALUE, MAX_MCO2_CONFIG_VALUE);
  config.max_mem_per_proc =
    read_config_int.template operator()<std::uint32_t>("max-mem-per-proc", config.max_mem_per_proc, MIN_MCO2_CONFIG_VALUE, MAX_MCO2_CONFIG_VALUE);
  // clang-format on

  if (const auto entry = vals.find("scheduler"); entry != vals.end()) {
    std::string algo = entry->second;

    if (algo.size() >= 2 && algo.front() == '"' && algo.back() == '"') {
      algo = algo.substr(1, algo.size() - 2);
    }

    if (algo == "fcfs") {
      config.scheduler = Algorithm::FCFS;
    } else if (algo == "rr") {
      config.scheduler = Algorithm::RR;
    } else {
      throw std::invalid_argument("scheduler must be either 'fcfs' or 'rr', got " + algo);
    }
  }

  if (config.min_ins > config.max_ins) {
    throw std::invalid_argument(
      std::format("min-ins must be less than or equal to max-ins, got {} and {}", config.min_ins, config.max_ins));
  }

  if (!is_power_of_two<std::uint32_t>(config.max_overall_mem) ||
      !is_power_of_two<std::uint32_t>(config.mem_per_frame) ||
      !is_power_of_two<std::uint32_t>(config.min_mem_per_proc) ||
      !is_power_of_two<std::uint32_t>(config.max_mem_per_proc)) {
    throw std::invalid_argument("memory config values must be powers of two");
  }

  if (config.mem_per_frame > config.max_overall_mem) {
    throw std::invalid_argument(
      std::format("mem-per-frame must be less than or equal to max-overall-mem, got {} and {}", config.mem_per_frame,
                  config.max_overall_mem));
  }

  if (config.max_overall_mem % config.mem_per_frame != 0) {
    throw std::invalid_argument(std::format("max-overall-mem must be evenly divisible by mem-per-frame, got {} and {}",
                                            config.min_mem_per_proc, config.max_mem_per_proc));
  }

  if (config.min_mem_per_proc > config.max_mem_per_proc) {
    throw std::invalid_argument(
      std::format("min-mem-per-proc must be less than or equal to max-mem-per-proc, got {} and {}",
                  config.min_mem_per_proc, config.max_mem_per_proc));
  }

  if (config.max_mem_per_proc > config.max_overall_mem) {
    throw std::invalid_argument(
      std::format("max-mem-per-proc must be less than or equal to max-overall-mem, got {} and {}",
                  config.max_mem_per_proc, config.max_overall_mem));
  }

  return config;
}

}  // namespace multitasking_os::config
