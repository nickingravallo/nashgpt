#include "hands.hpp"
#include "registry.hpp"
#include "solver.hpp"

#include <charconv>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
using turbofire::Card;
using std::string;
using std::invalid_argument;

constexpr auto help = R"(Usage:
  turbofire actions [BOARD] [--config FILE] [options]
  turbofire solve [BOARD] [--config FILE] [options]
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
    string board, db = TURBOFIRE_DB, name = "turbofire";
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
    else if (command == "status" || command == "init") throw invalid_argument("Unknown option " + key);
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
            if (key == "db" || key == "p1-range" || key == "p2-range")
                value = (file.parent_path() / value).string();
            apply_option(o, key, value, "config");
        } catch (const invalid_argument& error) {
            throw invalid_argument(file.string() + ":" + std::to_string(n) + ": " + error.what());
        }
    }
    if (input.bad()) throw invalid_argument("Cannot read config " + file.string());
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
    for (int i = 2; i < argc; ++i) {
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
    if (!game) return o;
    if (o.board.empty()) throw invalid_argument("Missing board");
    if (command == "solve" && o.tree && (o.view || !o.path.empty()))
        throw invalid_argument("--tree conflicts with --view or --path");
    if (std::int64_t(state.pot) + state.p1stack + state.p2stack > std::numeric_limits<int>::max())
        throw invalid_argument("Chip total too large");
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

void run(const Options& o, bool preview) {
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
        solver.write_preview(std::cout, state);
        std::cout << '\n';
        return;
    }
    const double mass = compatible_mass(hero, villain);
    const unsigned cores = solver.allocated_workers(o.state, o.turn);
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    std::signal(SIGPIPE, SIG_IGN);
    solver.interrupted = [] { return interrupted.load(std::memory_order_relaxed) != 0; };
    Registry registry(o.db);
    registry.start(o.name, cores, o.board.substr(0, 6));
    auto values = solver.train(o.state, o.turn, o.iterations);
    double ev = std::inner_product(hero.begin(), hero.end(), values.begin(), 0.0) / mass;
    double exploit = o.exploit ? 100.0 * solver.exploitability(o.state, mass) / o.state.pot : 0;
    std::cout << std::setprecision(10) << "{\"board\":\"" << o.board << "\",\"iterations\":" << o.iterations
              << ",\"cores\":" << cores << ",\"action_nodes\":" << solver.action_nodes
              << ",\"strategy_bytes\":" << solver.strategy_bytes << ",\"hero_ev\":" << ev;
    if (o.exploit) std::cout << ",\"exploitability_pct\":" << exploit;
    if (o.tree) {
        std::cout << ",\"tree\":";
        solver.write_tree(std::cout, o.state, o.turn);
    } else {
        std::cout << ",\"node\":";
        solver.write_view(std::cout, o.state, path, o.view, !o.view);
    }
    std::cout << "}" << std::endl;
    if (!std::cout) throw std::runtime_error("Could not write solution");
}
}

int main(int argc, char** argv) {
    try {
        string command = argc > 1 ? argv[1] : "--help";
        if (command == "--help" || command == "-h" || command == "help") {
            std::cout << help;
            return 0;
        }
        if (command != "actions" && command != "solve" && command != "init" && command != "status")
            throw invalid_argument("Unknown command " + command + " (see --help)");
        auto options = parse(argc, argv, command);
        if (command == "init" || command == "status") {
            Registry registry(options.db);
            if (command == "status") registry.status();
        } else run(options, command == "actions");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return interrupted ? 128 + interrupted.load() : 1;
    }
}
