#include "hands.hpp"
#include "parallel.hpp"
#include "registry.hpp"
#include "solver.hpp"

#include <charconv>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {
using turbofire::Card;
using std::string;
using std::invalid_argument;

constexpr auto help = R"(Usage:
  turbofire actions [BOARD] [--config FILE] [options]
  turbofire solve [BOARD] [--config FILE] [options]
  turbofire worker [--config FILE] [--db FILE] [--queue FILE] [options]
  turbofire signal PID|all GO|PAUSE|STOP|FINISH [--config FILE] [--db FILE]
  turbofire status [--config FILE] [--db FILE]
  turbofire init [--config FILE] [--db FILE]
)";

std::atomic<int> interrupted{0};
static_assert(std::atomic<int>::is_always_lock_free);
void stop(int signal) {
    interrupted.store(signal, std::memory_order_relaxed);
}

int integer(std::string_view field, const string& option, int minimum = 1) {
    int value;
    auto end = field.data() + field.size();
    auto result = std::from_chars(field.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value < minimum)
        throw invalid_argument(option + " requires an integer >= " + std::to_string(minimum));
    return value;
}

string trim(const string& field) {
    auto start = field.find_first_not_of(" \t\r");
    if (start == string::npos) return {};
    return field.substr(start, field.find_last_not_of(" \t\r") - start + 1);
}

std::vector<string> split(const string& value) {
    std::vector<string> fields;
    for (size_t begin = 0;;) {
        auto end = value.find(',', begin);
        fields.push_back(trim(value.substr(begin, end - begin)));
        if (fields.back().empty()) throw invalid_argument("Empty list entry");
        if (end == string::npos) return fields;
        begin = end + 1;
    }
}

std::vector<double> sizes(const string& value, bool raise = false) {
    std::vector<double> result;
    if (value == "none") return result;
    for (const auto& field : split(value)) {
        if (field == "allin") {
            result.push_back(std::numeric_limits<int>::max());
            continue;
        }
        char* end;
        double number = std::strtod(field.c_str(), &end);
        if (*end || !std::isfinite(number) || number <= 0)
            throw invalid_argument("Invalid size " + field);
        if (raise && number <= 1) throw invalid_argument("Raise-to multiples must exceed one");
        result.push_back(number);
    }
    return result;
}

void configure(BettingConfig& betting, const string& option, string value) {
    int first = FLOP, last = RIVER;
    auto colon = value.find(':');
    if (colon != string::npos) {
        auto street = trim(value.substr(0, colon));
        if (street == "flop") first = last = FLOP;
        else if (street == "turn") first = last = TURN;
        else if (street == "river") first = last = RIVER;
        else throw invalid_argument("Unknown street " + street);
        value = trim(value.substr(colon + 1));
    }
    for (int i = first; i <= last; ++i) {
        auto& rules = betting[i];
        if (option == "raise-cap") rules.raise_cap = integer(value, option, 0);
        else if (option == "raises") rules.raise_to_multipliers = sizes(value, true);
        else if (option == "p2-bets") rules.p2_bet_pot_fractions = sizes(value);
        else {
            if (option == "bets") rules.p2_bet_pot_fractions.reset();
            else if (!rules.p2_bet_pot_fractions) rules.p2_bet_pot_fractions = rules.bet_pot_fractions;
            rules.bet_pot_fractions = sizes(value);
        }
    }
}

Card add_card(std::string_view field, GameState& state) {
    if (field.size() != 2) throw invalid_argument("Expected a card such as As");
    auto rank = std::string_view("23456789TJQKA").find(field[0]);
    auto suit = std::string_view("shdc").find(field[1]);
    if (rank == string::npos || suit == string::npos)
        throw invalid_argument("Invalid card " + string(field));
    Card card = 13 * suit + rank;
    auto bit = Hands::card_bit(card);
    if (state.board & bit) throw invalid_argument("Duplicate card " + string(field));
    state.board |= bit;
    return card;
}

struct Options {
    GameState state{};
    BettingConfig betting{};
    string board, queue, db = TURBOFIRE_DB, name = "turbofire";
    std::filesystem::path p1 = TURBOFIRE_RANGE_DIR "/hu_bb_vs_sb/bb_3bet.csv";
    std::filesystem::path p2 = TURBOFIRE_RANGE_DIR "/hu_bb_vs_sb/sb_call_3bet.csv";
    std::array<Card, 3> flop{};
    std::optional<Card> turn;
    std::vector<string> path;
    int iterations = 1;
    unsigned cores = 0;
    bool shared = true, view = false, tree = false, exploit = false;
};

bool is_switch(const string& key) {
    return key == "view" || key == "tree" || key == "exploitability";
}

void apply_option(Options& o, const string& key, const string& value, const string& command) {
    auto& state = o.state;
    if (key == "db" && command != "actions") o.db = value;
    else if (key == "queue" && (command == "worker" || command == "config")) o.queue = value;
    else if (command == "signal" || command == "status" || command == "init") throw invalid_argument("Unknown option " + key);
    else if (key == "board") {
        if (value.size() != 6 && value.size() != 8 && value.size() != 10)
            throw invalid_argument("Expected three to five cards such as AsKdQh");
        o.board = value;
        state.board = 0;
        state.street = value.size() / 2 - 3;
        o.turn.reset();
        for (size_t i = 0; i < value.size(); i += 2) {
            auto card = add_card(value.substr(i, 2), state);
            if (i < 6) o.flop[i / 2] = card;
            else if (i == 6) o.turn = card;
        }
    } else if (key == "pot") state.pot = integer(value, key);
    else if (key == "stack") state.p1stack = state.p2stack = integer(value, key);
    else if (key == "p1-stack") state.p1stack = integer(value, key);
    else if (key == "p2-stack") state.p2stack = integer(value, key);
    else if (key == "bets" || key == "p1-bets" || key == "p2-bets" ||
             key == "raises" || key == "raise-cap") configure(o.betting, key, value);
    else if (key == "path") o.path = split(value);
    else if (command == "actions") throw invalid_argument("Unknown option " + key);
    else if (key == "p1-range") o.p1 = value;
    else if (key == "p2-range") o.p2 = value;
    else if (key == "iterations") o.iterations = integer(value, key);
    else if (key == "cores") o.cores = integer(value, key);
    else if (key == "name") {
        if (value.find_first_of("\t\r\n") != string::npos) throw invalid_argument("Invalid process name");
        o.name = value;
    } else if (is_switch(key)) {
        if (value != "true" && value != "false") throw invalid_argument(key + " requires true or false");
        if (key == "view") o.view = value == "true";
        else if (key == "tree") o.tree = value == "true";
        else o.exploit = value == "true";
    } else if (key == "mode") {
        if (value != "shared" && value != "full") throw invalid_argument("Expected shared or full");
        o.shared = value == "shared";
    } else throw invalid_argument("Unknown option " + key);
}

void read_config(Options& o, const std::filesystem::path& file) {
    std::ifstream input(file);
    if (!input) throw invalid_argument("Cannot open config " + file.string());
    string line;
    for (int n = 1; std::getline(input, line); ++n) {
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        try {
            auto sep = line.find('=');
            if (sep == string::npos || line.find('\0') != string::npos)
                throw invalid_argument("Expected key = value");
            auto key = trim(line.substr(0, sep));
            auto value = trim(line.substr(sep + 1));
            if (key.empty() || value.empty()) throw invalid_argument("Expected key = value");
            if (key == "db" || key == "queue" || key == "p1-range" || key == "p2-range")
                value = (file.parent_path() / value).string();
            apply_option(o, key, value, "config");
        } catch (const invalid_argument& error) {
            throw invalid_argument(file.string() + ":" + std::to_string(n) + ": " + error.what());
        }
    }
    if (input.bad()) throw invalid_argument("Cannot read config " + file.string());
}

void check_chips(const GameState& state) {
    if (std::int64_t(state.pot) + state.p1stack + state.p2stack > std::numeric_limits<int>::max())
        throw invalid_argument("Chip total too large");
}

Options parse(int argc, char** argv, const string& command) {
    Options o;
    auto& state = o.state;
    state.prev_act = NONE;
    state.pot = 40;
    state.p1stack = state.p2stack = 80;
    const bool game = command == "solve" || command == "actions";
    std::vector<std::pair<string, string>> overrides;
    bool has_config = false, has_board = false;
    for (int i = command == "signal" ? 4 : 2; i < argc; ++i) {
        string key = argv[i];
        if (key.compare(0, 2, "--") != 0) {
            if (!game || has_board) throw invalid_argument("Unexpected argument " + key);
            overrides.emplace_back("board", key);
            has_board = true;
            continue;
        }
        key.erase(0, 2);
        if (is_switch(key)) {
            overrides.emplace_back(key, "true");
        } else if (key.compare(0, 3, "no-") == 0 && is_switch(key.substr(3))) {
            overrides.emplace_back(key.substr(3), "false");
        } else {
            if (++i >= argc || !*argv[i] || std::string_view(argv[i]).substr(0, 2) == "--")
                throw invalid_argument("Missing value for --" + key);
            if (key == "config") {
                if (has_config) throw invalid_argument("Specify only one --config");
                read_config(o, argv[i]);
                has_config = true;
            } else overrides.emplace_back(key, argv[i]);
        }
    }
    for (const auto& [key, value] : overrides) apply_option(o, key, value, command);
    if (!game && command != "worker") return o;
    if (command != "worker" && o.board.empty()) throw invalid_argument("Missing board");
    if (command != "actions" && o.tree && (o.view || !o.path.empty()))
        throw invalid_argument("--tree conflicts with --view or --path");
    if (command != "worker") check_chips(state);
    return o;
}

double compatible_mass(const std::vector<float>& hero, const std::vector<float>& villain) {
    std::array<std::uint64_t, 1326> masks;
    for (int i = 0; i < 1326; ++i) masks[i] = Hands::get_mask_for_combo(i);
    double total = 0;
    for (int i = 0; i < 1326; ++i) {
        if (!hero[i]) continue;
        for (int j = 0; j < 1326; ++j)
            if (!(masks[i] & masks[j])) total += double(hero[i]) * villain[j];
    }
    if (!total) throw invalid_argument("No compatible hands in these ranges on this board");
    return total;
}

struct WorkerStopped {};

bool proceed(Registry& registry, bool solving) {
    while (!interrupted) {
        const auto signal = registry.control();
        if (signal == "GO") return true;
        if (signal == "FINISH") return solving;
        if (signal == "STOP") return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void run(const Options& o, bool preview, std::ostream& out, Registry* worker = nullptr) {
    auto state = o.state;
    auto hero = preview ? std::vector<float>(1326) : Hands::load_range(o.p1, state.board);
    auto villain = preview ? std::vector<float>(1326) : Hands::load_range(o.p2, state.board);
    Solver solver(o.flop, hero, villain, o.shared, o.betting, preview ? 1 : o.cores, true);
    std::vector<int> path;
    for (const auto& step : o.path) {
        if (Solver::is_chance(state)) {
            path.push_back(add_card(step, state));
        } else {
            int choice = integer(step, "Action choice", 0);
            auto actions = solver.get_legal_actions(state);
            if (size_t(choice) >= actions.size()) throw invalid_argument("Unavailable action " + step);
            state = Solver::next_state(state, actions[choice]);
            path.push_back(choice);
        }
    }
    if (preview) {
        solver.write_preview(out, state);
        out << '\n';
        return;
    }
    const double mass = compatible_mass(hero, villain);
    const unsigned cores = solver.allocated_workers(o.state, o.turn);
    solver.interrupted = [] { return interrupted.load(std::memory_order_relaxed) != 0; };
    std::optional<Registry> registry;
    if (worker) {
        solver.before_iteration = [worker] {
            if (!proceed(*worker, true)) throw WorkerStopped{};
        };
    } else {
        registry.emplace(o.db);
        registry->start(o.name, cores, o.board.substr(0, 6));
    }
    auto values = solver.train(o.state, o.turn, o.iterations);
    if (worker && !proceed(*worker, true)) throw WorkerStopped{};
    double ev = std::inner_product(hero.begin(), hero.end(), values.begin(), 0.0) / mass;
    double exploit = o.exploit ? 100.0 * solver.exploitability(o.state, mass) / o.state.pot : 0;
    out << std::setprecision(10) << "{\"board\":\"" << o.board << "\",\"iterations\":" << o.iterations
        << ",\"cores\":" << cores << ",\"action_nodes\":" << solver.action_nodes
        << ",\"strategy_bytes\":" << solver.strategy_bytes << ",\"hero_ev\":" << ev;
    if (worker) out << ",\"pot\":" << o.state.pot << ",\"p1stack\":" << o.state.p1stack
                    << ",\"p2stack\":" << o.state.p2stack;
    if (o.exploit) out << ",\"exploitability_pct\":" << exploit;
    if (o.tree) {
        out << ",\"tree\":";
        solver.write_tree(out, o.state, o.turn);
    } else {
        out << ",\"node\":";
        solver.write_view(out, o.state, path, o.view, !o.view);
    }
    out << "}" << std::endl;
    if (!out) throw std::runtime_error("Could not write solution");
}

std::filesystem::path create_worker_directory(const std::filesystem::path& queue) {
    const auto dir = queue.parent_path() / "results";
    std::filesystem::create_directories(dir);
    auto path = (dir / ("worker-" + std::to_string(getpid()) + "-XXXXXX")).string();
    if (!mkdtemp(path.data()))
        throw std::system_error(errno, std::generic_category(), "Cannot create " + path);
    std::cerr << "Worker output " << path << '\n';
    return path;
}

void run_worker_job(const Options& o, Registry& registry, const std::filesystem::path& path) {
    const auto partial = path.string() + ".part";
    std::ofstream out(partial);
    if (!out) throw std::runtime_error("Cannot create " + partial);
    try {
        run(o, false, out, &registry);
        out.close();
        if (!out) throw std::runtime_error("Cannot close " + partial);
        const int fd = open(partial.c_str(), O_WRONLY);
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "Cannot open " + partial);
        const int result = fsync(fd);
        const int error = errno;
        close(fd);
        if (result < 0) throw std::system_error(error, std::generic_category(), "Cannot sync " + partial);
        std::filesystem::rename(partial, path);
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        throw;
    }
}

void work(const Options& options) {
    const auto queue = options.queue.empty()
        ? std::filesystem::path(options.db).parent_path() / "solves.sqlite3"
        : std::filesystem::path(options.queue);
    if (!std::filesystem::is_regular_file(queue))
        throw invalid_argument("Cannot open solve queue " + queue.string());
    const auto directory = create_worker_directory(queue);
    std::uint64_t run_number = 0;
    Registry registry(options.db);
    registry.worker(queue.string(), options.name, options.cores ? options.cores : default_solver_workers());
    while (proceed(registry, false)) {
        auto job = registry.claim();
        if (!job) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }
        try {
            auto o = options;
            apply_option(o, "board", job->flop, "worker");
            auto chips = [](std::int64_t value) {
                if (value < 1 || value > std::numeric_limits<int>::max())
                    throw invalid_argument("Invalid chip count");
                return static_cast<int>(value);
            };
            o.state.pot = chips(job->pot);
            o.state.p1stack = chips(job->p1stack);
            o.state.p2stack = chips(job->p2stack);
            check_chips(o.state);
            const auto filename = "run-" + std::to_string(++run_number) + "-" + o.board + "-"
                + std::to_string(job->pot) + "-" + std::to_string(job->p1stack) + "-"
                + std::to_string(job->p2stack) + ".json";
            run_worker_job(o, registry, directory / filename);
            registry.release(JobOutcome::Done);
        } catch (const WorkerStopped&) {
            return;
        } catch (const invalid_argument& error) {
            std::cerr << job->flop << " " << job->pot << " " << job->p1stack << " "
                      << job->p2stack << ": " << error.what() << '\n';
            registry.release(JobOutcome::Rejected);
        }
    }
}
}

int main(int argc, char** argv) {
    try {
        string command = argc > 1 ? argv[1] : "--help";
        if (command == "--help" || command == "-h" || command == "help") {
            std::cout << help;
            return 0;
        }
        if (command == "signal" && argc < 4)
            throw invalid_argument("Expected signal PID|all GO|PAUSE|STOP|FINISH");
        if (command != "actions" && command != "solve" && command != "init" && command != "status"
            && command != "worker" && command != "signal")
            throw invalid_argument("Unknown command " + command + " (see --help)");
        auto options = parse(argc, argv, command);
        if (command == "init" || command == "status" || command == "signal") {
            Registry registry(options.db);
            if (command == "status") registry.status();
            if (command == "signal")
                registry.send(string(argv[2]) == "all" ? 0 : integer(argv[2], "pid"), argv[3]);
        } else {
            std::signal(SIGINT, stop);
            std::signal(SIGTERM, stop);
            std::signal(SIGPIPE, SIG_IGN);
            if (command == "worker") work(options);
            else run(options, command == "actions", std::cout);
        }
        return interrupted ? 128 + interrupted.load() : 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return interrupted ? 128 + interrupted.load() : 1;
    }
}
