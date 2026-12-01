#include "cli.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <exception>
#include <format>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

using namespace multitasking_os;

std::uint32_t parse_address(const std::string& val) {
  std::uint32_t res{};

  const char* first = val.data();
  const char* last = first + val.size();

  int base = 10;

  if (val.size() > 2 && val[0] == '0' && (val[1] == 'x' || val[1] == 'X')) {
    first += 2;
    base = 16;
  }

  const auto [ptr, err_code] = std::from_chars(first, last, res, base);

  if (err_code != std::errc{} || ptr != last) {
    throw std::invalid_argument("invalid memory address");
  }

  return res;
}

std::uint16_t parse_value(const std::string& val) {
  std::uint32_t res{};

  const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), res);

  if (ec != std::errc{} || ptr != val.data() + val.size()) {
    throw std::invalid_argument(std::format("Invalid 16-bit unsigned integer {}", val));
  }

  return static_cast<std::uint16_t>(std::min(res, 65535u));
}

std::vector<process::Instruction> parse_instructions(const std::string& src) {
  std::vector<process::Instruction> res;

  std::istringstream stream(src);
  std::string part;

  while (std::getline(stream, part, ';')) {
    std::istringstream line(part);

    std::string op;

    if (!(line >> op)) {
      continue;
    }

    process::Instruction instruction;

    if (op == "DECLARE") {
      std::string val;

      if (!(line >> instruction.target >> val)) {
        throw std::invalid_argument("invalid DECLARE instruction");
      }

      instruction.operation = process::Operation::DECLARE;
      instruction.value = parse_value(val);
    } else if (op == "ADD" || op == "SUBTRACT") {
      if (!(line >> instruction.target >> instruction.lhs >> instruction.rhs)) {
        throw std::invalid_argument("invalid arithmetic instruction");
      }

      instruction.operation = op == "ADD" ? process::Operation::ADD : process::Operation::SUBTRACT;
    } else if (op == "READ") {
      std::string addr;

      if (!(line >> instruction.target >> addr)) {
        throw std::invalid_argument("invalid READ instruction");
      }

      instruction.operation = process::Operation::READ;
      instruction.memory_address = parse_address(addr);
    } else if (op == "WRITE") {
      std::string addr;

      if (!(line >> addr >> instruction.lhs)) {
        throw std::invalid_argument("invalid WRITE instruction");
      }

      instruction.operation = process::Operation::WRITE;
      instruction.memory_address = parse_address(addr);
    } else if (op == "SLEEP") {
      if (!(line >> instruction.sleep_ticks)) {
        throw std::invalid_argument("invalid SLEEP instruction");
      }

      instruction.operation = process::Operation::SLEEP;
    } else if (op.rfind("PRINT(", 0) == 0 || op == "PRINT") {
      instruction.operation = process::Operation::PRINT;

      std::string rest = part.substr(part.find("PRINT") + 5);
      const auto first = rest.find('"');
      const auto last = rest.rfind('"');

      if (first != std::string::npos && last > first) {
        instruction.message = rest.substr(first + 1, last - first - 1);

        const auto plus = rest.find('+', last);

        if (plus != std::string::npos) {
          std::string var = rest.substr(plus + 1);

          var.erase(std::remove_if(var.begin(), var.end(), [](unsigned char c) { return std::isspace(c); }), var.end());

          instruction.rhs = var;
          instruction.target = "__PRINT_CONCAT__";
        }
      } else {
        throw std::invalid_argument("invalid PRINT instruction");
      }
    } else {
      throw std::invalid_argument("invalid instruction: " + op);
    }

    res.push_back(std::move(instruction));
  }

  if (res.empty() || res.size() > 50) {
    throw std::invalid_argument("invalid command: instruction count must be 1-50");
  }

  return res;
}

}  // namespace

namespace multitasking_os::cli {

CLI::CLI(std::string config_file) : config_file_(std::move(config_file)) {}

void CLI::run() {
  std::cout << "Welcome to CSOPESY Emulator!\n"
            << '\n'
            << "Developers:\n"
            << "Panaligan, Louis Raphael\n"
            << "Lopez, Kent Xavier\n"
            << '\n'
            << "Last updated: 2026-12-01\n";

  std::string line;

  while (true) {
    std::cout << '\n';

    std::cout << "root:\\> ";

    if (!std::getline(std::cin, line)) {
      break;
    }

    const std::vector<std::string> args = tokenize(line);

    if (args.empty()) {
      continue;
    }

    const std::string& cmd = args.front();

    if (cmd == "exit" && args.size() == 1) {
      break;
    }

    if (!is_initialized_) {
      if (cmd == "initialize" && args.size() == 1) {
        initialize();
      } else {
        std::cout << "Error: configuration not initialized\n";
      }

      continue;
    }

    if (cmd == "screen") {
      handle_screen(args);
    } else if (cmd == "scheduler-start" && args.size() == 1) {
      scheduler_->start_generating();

      std::cout << "Scheduler process generation started\n";
    } else if (cmd == "scheduler-stop" && args.size() == 1) {
      scheduler_->stop_generating();

      std::cout << "Scheduler process generation stopped\n";
    } else if (cmd == "process-smi" && args.size() == 1) {
      scheduler_->print_process_smi(std::cout);
    } else if (cmd == "vmstat" && args.size() == 1) {
      scheduler_->print_vmstat(std::cout);
    } else if (cmd == "report-util" && args.size() == 1) {
      if (scheduler_->write_report("csopesy-log.txt")) {
        std::cout << "Report generated at 'csopesy-log.txt'\n";
      } else {
        std::cout << "Error: unable to write 'csopesy-log.txt'\n";
      }
    } else if (cmd == "initialize" && args.size() == 1) {
      std::cout << "Error: configuration already initialized\n";
    } else {
      std::cout << "Error: unknown command input\n";
    }
  }

  if (scheduler_) {
    scheduler_->stop();
  }

  std::cout << "Terminating emulator...\n";
}

std::vector<std::string> CLI::tokenize(const std::string& line) {
  std::vector<std::string> args;

  std::string token;

  bool quoted = false;
  bool escaped = false;

  for (char ch : line) {
    if (escaped) {
      token.push_back(ch);

      escaped = false;

      continue;
    }

    if (quoted && ch == '\\') {
      escaped = true;

      continue;
    }

    if (ch == '"') {
      quoted = !quoted;

      continue;
    }

    if (std::isspace(static_cast<unsigned char>(ch)) && !quoted) {
      if (!token.empty()) {
        args.push_back(std::move(token));

        token.clear();
      }
    } else {
      token.push_back(ch);
    }
  }

  if (!token.empty()) {
    args.push_back(std::move(token));
  }

  return args;
}

void CLI::initialize() {
  try {
    const config::Config config = config::Config::load(config_file_);

    scheduler_ = std::make_unique<scheduler::Scheduler>(config);

    scheduler_->start();

    is_initialized_ = true;

    std::cout << "Configuration file loaded successfully\n"
              << "  CPU cores: " << config.num_cpu << '\n'
              << "  Scheduler: " << (config.scheduler == config::Algorithm::FCFS ? "FCFS" : "RR") << '\n'
              << "  Quantum cycles: " << config.quantum_cycles << '\n'
              << "  Batch process frequency: " << config.batch_process_freq << '\n'
              << "  Minimum instructions: " << config.min_ins << '\n'
              << "  Maximum instructions: " << config.max_ins << '\n'
              << "  Delays per execution: " << config.delays_per_exec << '\n'
              << "  Maximum overall memory: " << config.max_overall_mem << '\n'
              << "  Memory per frame: " << config.mem_per_frame << '\n'
              << "  Minimum memory per process: " << config.min_mem_per_proc << '\n'
              << "  Maximum memory per process: " << config.max_mem_per_proc << '\n';
  } catch (const std::exception& err) {
    std::cout << "Error: " << err.what() << '\n';
  }
}

void CLI::handle_screen(const std::vector<std::string>& args) {
  if (args.size() == 2 && args[1] == "-ls") {
    std::cout << scheduler_->status_report();

    return;
  }

  if (args.size() == 4 && args[1] == "-s") {
    try {
      const std::uint32_t size = parse_address(args[3]);

      if (!scheduler_->create_process(args[2], size)) {
        std::cout << "Error: invalid memory allocation or duplicate process name\n";
      }
    } catch (const std::exception& err) {
      std::cout << "Error: " << err.what() << '\n';
    }

    return;
  }

  if (args.size() == 5 && args[1] == "-c") {
    try {
      const std::uint32_t size = parse_address(args[3]);
      std::vector<process::Instruction> instructions = parse_instructions(args[4]);

      if (!scheduler_->create_process(args[2], size, std::move(instructions))) {
        std::cout << "Error: invalid memory allocation or duplicate process name\n";
      }
    } catch (const std::exception& err) {
      std::cout << "Error: " << err.what() << '\n';
    }

    return;
  }

  if (args.size() != 3 || args[1] != "-r") {
    std::cout
      << "Usage: screen -s <process-name> <memory-size> | screen -c <name> <memory-size> \"<instructions>\" | screen -r <process-name> | screen -ls\n";

    return;
  }

  if (scheduler_->is_process_finished(args[2])) {
    if (const auto failure = scheduler_->process_failure(args[2])) {
      std::cout << *failure << '\n';
    } else {
      std::cout << "Error: process " << args[2] << " not found.\n";
    }

    return;
  }

  process_screen(args[2]);
}

void CLI::process_screen(const std::string& name) {
  scheduler_->set_screened_process(name);

  std::string line;

  while (true) {
    std::cout << '\n';

    std::cout << "root:\\" << name << "> ";

    if (!std::getline(std::cin, line)) {
      break;
    }

    const std::vector<std::string> args = tokenize(line);

    if (args.empty()) {
      continue;
    }

    const std::string& cmd = args.front();

    if (cmd == "exit" && args.size() == 1) {
      break;
    }

    if (cmd == "process-smi" && args.size() == 1) {
      scheduler_->print_process_info(name, std::cout);
    } else if (cmd == "vmstat" && args.size() == 1) {
      scheduler_->print_vmstat(std::cout);
    } else {
      std::cout << "Error: unknown command input\n";
    }
  }

  scheduler_->set_screened_process(std::nullopt);
}

}  // namespace multitasking_os::cli
