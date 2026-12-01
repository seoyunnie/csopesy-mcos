#include "scheduler.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <ios>
#include <iostream>
#include <sstream>
#include <utility>

namespace multitasking_os::scheduler {

using namespace std::chrono_literals;

Scheduler::Scheduler(config::Config config)
    : config_(std::move(config)),
      memory_manager_(config_),
      cores_(static_cast<std::size_t>(config_.num_cpu)),
      random_engine_(std::random_device{}()) {}

Scheduler::~Scheduler() {
  stop();
}

void Scheduler::set_screened_process(std::optional<std::string> name) {
  std::lock_guard<std::mutex> lock(mutex_);

  screened_process_name_ = std::move(name);
}

void Scheduler::start() {
  std::lock_guard lock(mutex_);

  if (worker_.joinable()) {
    return;
  }

  is_shutting_down_ = false;

  worker_ = std::thread(&Scheduler::run, this);
}

void Scheduler::stop() {
  {
    std::lock_guard lock(mutex_);

    is_shutting_down_ = true;
  }

  if (worker_.joinable()) {
    worker_.join();
  }
}

void Scheduler::start_generating() {
  std::lock_guard lock(mutex_);

  is_generating_ = true;
}

void Scheduler::stop_generating() {
  std::lock_guard lock(mutex_);

  is_generating_ = false;
}

bool Scheduler::is_generating() const {
  std::lock_guard lock(mutex_);

  return is_generating_;
}

bool Scheduler::contains_process(const std::string& name) const {
  std::lock_guard lock(mutex_);

  return static_cast<bool>(find_by_name_locked(name));
}

bool Scheduler::is_process_finished(const std::string& name) const {
  std::lock_guard lock(mutex_);

  const std::shared_ptr<process::Process> process = find_by_name_locked(name);

  return !process || process->finished();
}

std::optional<std::string> Scheduler::process_failure(const std::string& name) const {
  std::lock_guard lock(mutex_);

  const std::shared_ptr<process::Process> process = find_by_name_locked(name);

  if (!process || !process->access_violation_address) {
    return std::nullopt;
  }

  std::ostringstream out;

  out << "Process " << name << " shut down due to memory access violation error that occurred at "
      << process->access_violation_time << ". 0x" << std::hex << std::uppercase << *process->access_violation_address
      << " invalid.";

  return out.str();
}

bool Scheduler::create_process(const std::string& name, std::uint32_t mem_size,
                               std::vector<process::Instruction> instructions) {
  std::lock_guard lock(mutex_);

  if (find_by_name_locked(name)) {
    return false;
  }

  try {
    create_process_locked(name, mem_size, std::move(instructions));

    return true;
  } catch (const std::exception&) {
    return false;
  }
}

void Scheduler::print_process_info(const std::string& name, std::ostream& out) const {
  std::lock_guard lock(mutex_);

  const std::shared_ptr<process::Process> process = find_by_name_locked(name);

  if (!process) {
    out << "Error: process " << name << " not found\n";

    return;
  }

  // clang-format off
  out << "Process name: " << process->name << '\n'
      << "ID: " << process->id << '\n'
      << "Memory: " << process->memory_size << " bytes\n"
      << "Resident pages: " << (memory_manager_.contains(process->id) ? memory_manager_.resident_pages(process->id) : 0) << '\n'
      << "Logs:\n";
  // clang-format on

  for (const auto& log : process->logs) {
    out << "  [" << log.timestamp << "] Core: " << log.core << " \"" << log.message << "\"\n";
  }

  out << '\n';

  if (process->finished()) {
    out << "Finished!\n";
  } else {
    out << "Current instruction line: " << std::min(process->program_counter, process->code.size()) << '\n'
        << "Lines of code: " << process->code.size() << '\n';
  }
}

void Scheduler::print_process_smi(std::ostream& out) const {
  std::lock_guard lock(mutex_);

  const auto used_core_cnt =
    std::count_if(cores_.begin(), cores_.end(), [](const process::CPUCore& c) { return c.process_id.has_value(); });
  const double cpu_utilization_percentage =
    cores_.empty() ? 0.0 : 100.0 * static_cast<double>(used_core_cnt) / static_cast<double>(cores_.size());

  const memory::Statistics stats = memory_manager_.statistics();

  const double mem_utilization_percentage =
    (static_cast<double>(stats.used) / static_cast<double>(stats.total)) * 100.0;

  // clang-format off
  out << std::fixed << std::setprecision(2)
      << "CPU utilization: " << cpu_utilization_percentage << "%\n"
      << "Memory usage: " << stats.used << " B / " << stats.total << " B\n"
      << "Memory utilization: " << mem_utilization_percentage << "%\n";
  // clang-format on

  out << '\n';

  out << "Running processes:\n";

  for (const auto& process : processes_) {
    if (!process->finished()) {
      out << "  " << process->name << "  " << process->memory_size << " B\n";
    }
  }
}

void Scheduler::print_vmstat(std::ostream& out) const {
  std::lock_guard lock(mutex_);

  const auto stats = memory_manager_.statistics();

  // clang-format off
  out << "Total memory: " << stats.total << " B\n"
      << "Used memory: " << stats.used << " B\n"
      << "Free memory: " << stats.free << " B\n"
      << "Idle CPU ticks: " << idle_cpu_ticks_ << '\n'
      << "Active CPU ticks: " << active_cpu_ticks_ << '\n'
      << "Total CPU ticks: " << total_core_cycles_ << '\n'
      << "Num paged in: " << stats.paged_in << '\n'
      << "Num paged out: " << stats.paged_out << '\n'
      << memory_manager_.report()
      << "Process states:\n";
  // clang-format on

  for (const auto& process : processes_) {
    const char* state = "Ready";

    if (process->state == process::ProcessState::RUNNING) {
      state = "Running";
    } else if (process->state == process::ProcessState::BLOCKED) {
      state = "Blocked";
    } else if (process->state == process::ProcessState::FINISHED) {
      state = "Finished";
    }

    out << "  " << process->name << "  " << state << '\n';
  }
}

std::string Scheduler::status_report() const {
  std::lock_guard lock(mutex_);

  std::ostringstream out;

  const auto used_core_cnt =
    std::count_if(cores_.begin(), cores_.end(), [](const process::CPUCore& c) { return c.process_id.has_value(); });
  const double utilization_percentage =
    cores_.empty() ? 0.0 : 100.0 * static_cast<double>(used_core_cnt) / static_cast<double>(cores_.size());

  // clang-format off
  out << std::fixed << std::setprecision(2)
      << "CPU utilization: " << utilization_percentage << "%\n"
      << "Cores used: " << used_core_cnt << '\n'
      << "Cores available: " << cores_.size() - used_core_cnt << '\n';
  // clang-format on

  out << '\n';

  out << "Running processes:\n";

  bool is_any_running = false;

  for (const auto& process : processes_) {
    if (process->state != process::ProcessState::RUNNING) {
      continue;
    }

    is_any_running = true;

    out << "  " << process->name << "  (" << process->created_at
        << ")  Core: " << (process->last_core ? std::to_string(*process->last_core) : "-") << "  "
        << process->program_counter << " / " << process->code.size() << '\n';
  }

  if (!is_any_running) {
    out << "  (none)\n";
  }

  out << '\n';

  out << "Ready/blocked processes:\n";

  bool is_any_waiting = false;

  for (const auto& process : processes_) {
    if (process->state != process::ProcessState::READY && process->state != process::ProcessState::BLOCKED) {
      continue;
    }

    is_any_waiting = true;

    out << "  " << process->name << "  (" << process->created_at << ")  "
        << (process->state == process::ProcessState::READY ? "Ready" : "Blocked") << "  " << process->program_counter
        << " / " << process->code.size() << '\n';
  }

  if (!is_any_waiting) {
    out << "  (none)\n";
  }

  out << '\n';

  out << "Finished processes:\n";

  bool is_any_finished = false;

  for (const auto& process : processes_) {
    if (!process->finished()) {
      continue;
    }

    is_any_finished = true;

    out << "  " << process->name << "  (" << process->created_at << ")  Finished  " << process->code.size() << " / "
        << process->code.size() << '\n';
  }

  if (!is_any_finished) {
    out << "  (none)\n";
  }

  return out.str();
}

bool Scheduler::write_report(const std::string& filename) const {
  std::ofstream out(filename);

  if (!out) {
    return false;
  }

  out << status_report();

  return static_cast<bool>(out);
}

std::uint64_t Scheduler::tick_count() const {
  std::lock_guard lock(mutex_);

  return tick_;
}

std::string Scheduler::timestamp_now() {
  const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());

  std::tm local_time{};

#ifdef _WIN32
  localtime_s(&local_time, &now);
#else
  localtime_r(&now, &local_time);
#endif

  std::ostringstream out;

  out << std::put_time(&local_time, "%m/%d/%Y %H:%M:%S");

  return out.str();
}

std::shared_ptr<process::Process> Scheduler::find_by_name_locked(const std::string& name) const {
  const auto process =
    std::find_if(processes_.begin(), processes_.end(), [&](const auto& p) { return p->name == name; });

  return process == processes_.end() ? nullptr : *process;
}

std::shared_ptr<process::Process> Scheduler::find_by_id_locked(std::uint64_t id) const {
  const auto process = std::find_if(processes_.begin(), processes_.end(), [id](const auto& p) { return p->id == id; });

  return process == processes_.end() ? nullptr : *process;
}

std::shared_ptr<process::Process> Scheduler::create_process_locked(const std::string& name, std::uint32_t mem_size,
                                                                   std::vector<process::Instruction> instructions) {
  if (mem_size == 0) {
    const int min_power = std::countr_zero(config_.min_mem_per_proc);
    const int max_power = std::countr_zero(config_.max_mem_per_proc);

    std::uniform_int_distribution<int> mem_size_power_dist(min_power, max_power);

    mem_size = std::uint32_t{1} << mem_size_power_dist(random_engine_);
  }

  auto process = std::make_shared<process::Process>();

  process->id = next_id_++;
  process->name = name;
  process->memory_size = mem_size;
  process->created_tick = tick_;
  process->created_at = timestamp_now();

  memory_manager_.allocate(process->id, process->name, mem_size);

  if (instructions.empty()) {
    generate_program(*process);
  } else {
    process->code = std::move(instructions);
  }

  processes_.push_back(process);

  ready_queue_.push(process->id);

  return process;
}

void Scheduler::generate_program(process::Process& process) {
  std::uniform_int_distribution<std::uint64_t> cnt_dist(config_.min_ins, config_.max_ins);

  const std::uint64_t instruction_cnt = cnt_dist(random_engine_);

  for (std::uint64_t i = 0; i < instruction_cnt; ++i) {
    append_random_instruction(process, 0);
  }
}

void Scheduler::append_random_instruction(process::Process& process, std::uint64_t depth) {
  std::uniform_int_distribution<std::uint32_t> op_dist(0, depth < 3 ? 6 : 5);

  std::uniform_int_distribution<std::uint32_t> val_dist(0, 100);
  std::uniform_int_distribution<std::uint32_t> sleep_dist(1, 8);

  const std::uint32_t choice = op_dist(random_engine_);

  if (choice == 6) {
    std::uniform_int_distribution<std::uint32_t> repeat_dist(1, 2);
    std::uniform_int_distribution<std::uint32_t> body_dist(1, 2);

    const std::uint32_t repeats = repeat_dist(random_engine_);
    const std::uint32_t body_size = body_dist(random_engine_);

    for (std::uint32_t repeat = 0; repeat < repeats; ++repeat) {
      for (std::uint32_t i = 0; i < body_size; ++i) {
        append_random_instruction(process, depth + 1);
      }
    }

    return;
  }

  const std::string first = "v" + std::to_string(val_dist(random_engine_) % 8);
  const std::string second = "v" + std::to_string(val_dist(random_engine_) % 8);
  const std::string third = "v" + std::to_string(val_dist(random_engine_) % 8);

  process::Instruction instruction;

  switch (choice) {
    case 0:
      instruction.operation = process::Operation::PRINT;

      instruction.message = "Hello world from " + process.name + "!";

      break;
    case 1:
      instruction.operation = process::Operation::DECLARE;

      instruction.target = first;

      instruction.value = static_cast<std::uint16_t>(val_dist(random_engine_));

      break;
    case 2:
    case 3:
      instruction.operation = choice == 2 ? process::Operation::ADD : process::Operation::SUBTRACT;

      instruction.target = first;
      instruction.lhs = second;
      instruction.rhs = val_dist(random_engine_) % 2 == 0 ? std::to_string(val_dist(random_engine_) % 100) : third;

      break;
    case 4:
      instruction.operation = process::Operation::READ;

      instruction.target = first;
      instruction.memory_address = static_cast<std::uint32_t>((val_dist(random_engine_) % 16) * 2);

      break;
    case 5:
      instruction.operation = process::Operation::WRITE;

      instruction.memory_address = static_cast<std::uint32_t>((val_dist(random_engine_) % 16) * 2);
      instruction.lhs = std::to_string(val_dist(random_engine_) % 100);

      break;
    default:
      instruction.operation = process::Operation::SLEEP;

      instruction.sleep_ticks = sleep_dist(random_engine_);

      break;
  }

  process.code.push_back(std::move(instruction));
}

std::uint16_t Scheduler::operand_value(process::Process& process, const std::string& operand) {
  if (operand.empty()) {
    return 0;
  }

  const bool is_numeric =
    std::all_of(operand.begin(), operand.end(), [](unsigned char c) { return std::isdigit(c) != 0; });

  if (is_numeric) {
    return static_cast<std::uint16_t>(std::min<unsigned long>(std::stoul(operand), 65535));
  }

  return process.variables.try_emplace(operand, static_cast<std::uint16_t>(0)).first->second;
}

void Scheduler::execute_one(process::Process& process, std::size_t core) {
  if (process.program_counter >= process.code.size()) {
    finish(process);

    return;
  }

  const process::Instruction& instruction = process.code[process.program_counter];

  process.last_core = core;

  try {
    if (instruction.operation == process::Operation::DECLARE) {
      memory_manager_.touch_symbol_table(process.id);
    } else if (instruction.operation == process::Operation::READ ||
               instruction.operation == process::Operation::WRITE) {
      (void)memory_manager_.read(process.id, instruction.memory_address);
    }
  } catch (const memory::AccessViolation& violation) {
    process.access_violation_address = violation.address();

    const std::string violation_ts = timestamp_now();

    process.access_violation_time = violation_ts.substr(violation_ts.size() - 8);

    finish(process);

    return;
  }

  ++process.program_counter;

  switch (instruction.operation) {
    case process::Operation::PRINT: {
      std::string msg = instruction.message;

      if (instruction.target == "__PRINT_CONCAT__") {
        msg += std::to_string(operand_value(process, instruction.rhs));
      }

      process.logs.push_back({tick_, core, timestamp_now(), msg});

      if (screened_process_name_ && process.name == *screened_process_name_) {
        std::cout << msg << '\n' << std::flush;
      }

      break;
    }
    case process::Operation::DECLARE:
      assign_variable(process, instruction.target, instruction.value);

      break;
    case process::Operation::ADD: {
      const std::uint32_t res = static_cast<std::uint32_t>(operand_value(process, instruction.lhs)) +
                                static_cast<std::uint32_t>(operand_value(process, instruction.rhs));

      assign_variable(process, instruction.target, static_cast<std::uint16_t>(std::min(res, 65535u)));

      break;
    }
    case process::Operation::SUBTRACT: {
      const std::int32_t res = static_cast<std::int32_t>(operand_value(process, instruction.lhs)) -
                               static_cast<std::int32_t>(operand_value(process, instruction.rhs));

      assign_variable(process, instruction.target, static_cast<std::uint16_t>(std::clamp(res, 0, 65535)));

      break;
    }
    case process::Operation::READ:
      assign_variable(process, instruction.target, memory_manager_.read(process.id, instruction.memory_address));

      break;
    case process::Operation::WRITE:
      memory_manager_.write(process.id, instruction.memory_address, operand_value(process, instruction.lhs));

      break;
    case process::Operation::SLEEP:
      process.state = process::ProcessState::BLOCKED;

      process.sleep_remaining = instruction.sleep_ticks;

      release_core(core);

      break;
  }

  if (process.state != process::ProcessState::BLOCKED && process.program_counter >= process.code.size()) {
    finish(process);
  } else if (process.state == process::ProcessState::RUNNING) {
    process.delay_remaining = config_.delays_per_exec;
  }
}

void Scheduler::assign_variable(process::Process& process, const std::string& name, std::uint16_t value) {
  auto slot = process.variable_slots.find(name);

  if (slot == process.variable_slots.end()) {
    const std::size_t next_slot = memory_manager_.variable_count(process.id);

    if (!memory_manager_.declare_variable(process.id)) {
      return;
    }

    slot = process.variable_slots.emplace(name, next_slot).first;
  }

  memory_manager_.write(process.id, static_cast<std::uint32_t>(slot->second * sizeof(std::uint16_t)), value);

  process.variables[name] = value;
}

void Scheduler::finish(process::Process& process) {
  process.state = process::ProcessState::FINISHED;

  process.finished_tick = tick_;

  memory_manager_.release(process.id);

  for (auto& core : cores_) {
    if (core.process_id == process.id) {
      core.process_id.reset();
    }
  }
}

void Scheduler::release_core(std::size_t core_idx) {
  if (core_idx >= cores_.size() || !cores_[core_idx].process_id) {
    return;
  }

  const std::shared_ptr<process::Process> process = find_by_id_locked(*cores_[core_idx].process_id);

  cores_[core_idx].process_id.reset();

  if (process && process->state == process::ProcessState::RUNNING) {
    process->state = process::ProcessState::READY;

    process->quantum_used = 0;

    ready_queue_.push(process->id);
  }
}

std::shared_ptr<process::Process> Scheduler::pop_ready_locked() {
  while (!ready_queue_.empty()) {
    const std::uint64_t id = ready_queue_.front();

    ready_queue_.pop();

    const std::shared_ptr<process::Process> process = find_by_id_locked(id);

    if (process && process->state == process::ProcessState::READY) {
      return process;
    }
  }

  return nullptr;
}

void Scheduler::run() {
  while (true) {
    {
      std::lock_guard lock(mutex_);

      if (is_shutting_down_) {
        break;
      }

      ++tick_;

      if (is_generating_ && (tick_ == 1 || tick_ % config_.batch_process_freq == 0)) {
        std::ostringstream name;

        do {
          name.str({});
          name.clear();

          name << "process" << std::setw(2) << std::setfill('0') << next_generated_name_++;

        } while (find_by_name_locked(name.str()));

        create_process_locked(name.str());
      }

      for (auto& process : processes_) {
        if (process->state == process::ProcessState::BLOCKED && process->sleep_remaining > 0) {
          --process->sleep_remaining;

          if (process->sleep_remaining == 0) {
            process->state = process::ProcessState::READY;

            ready_queue_.push(process->id);
          }
        }
      }

      for (std::size_t core_idx = 0; core_idx < cores_.size(); ++core_idx) {
        auto& core = cores_[core_idx];

        if (!core.process_id) {
          const std::shared_ptr<process::Process> next_process = pop_ready_locked();

          if (next_process) {
            core.process_id = next_process->id;

            next_process->state = process::ProcessState::RUNNING;

            next_process->quantum_used = 0;

            next_process->last_core = core_idx;
          }
        }

        if (!core.process_id) {
          ++idle_cpu_ticks_;

          continue;
        }

        ++active_cpu_ticks_;

        const std::shared_ptr<process::Process> process = find_by_id_locked(*core.process_id);

        if (!process || process->state != process::ProcessState::RUNNING) {
          core.process_id.reset();

          continue;
        }

        if (process->delay_remaining > 0) {
          --process->delay_remaining;
        } else {
          execute_one(*process, core_idx);

          if (core.process_id && process->state == process::ProcessState::RUNNING &&
              config_.scheduler == config::Algorithm::RR) {
            ++process->quantum_used;

            if (process->quantum_used >= config_.quantum_cycles) {
              release_core(core_idx);
            }
          }
        }
      }

      total_core_cycles_ += cores_.size();
    }

    std::this_thread::sleep_for(10ms);
  }
}

}  // namespace multitasking_os::scheduler
