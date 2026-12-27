#include "registry.hpp"

#include <cerrno>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

void Registry::check(int result) const {
    if (result != SQLITE_OK)
        throw std::runtime_error(std::string("Process registry: ") + sqlite3_errmsg(db.get()));
}

void Registry::exec(const char* sql) const {
    check(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr));
}

Registry::Registry(const std::string& path) {
    sqlite3* connection = nullptr;
    const int result = sqlite3_open(path.c_str(), &connection);
    db.reset(connection);
    check(result);
    check(sqlite3_busy_timeout(db.get(), 5000));
    exec(R"(
        CREATE TABLE IF NOT EXISTS processes (
            pid INTEGER PRIMARY KEY CHECK(pid BETWEEN 1 AND 2147483647),
            name TEXT NOT NULL DEFAULT 'turbofire' CHECK(length(name) > 0),
            cores INTEGER NOT NULL CHECK(typeof(cores) = 'integer' AND cores > 0),
            flop TEXT NOT NULL CHECK(length(flop) = 6),
            started_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
        )
    )");
    check(sqlite3_create_function(db.get(), "pid_gone", 1, SQLITE_UTF8, nullptr,
        [](sqlite3_context* context, int, sqlite3_value** args) {
            const int pid = sqlite3_value_int(args[0]);
            sqlite3_result_int(context, kill(pid, 0) == -1 && errno == ESRCH);
        }, nullptr, nullptr));
    exec("DELETE FROM processes WHERE pid_gone(pid)");
}

void Registry::start(const std::string& name, unsigned cores, const std::string& flop) {
    sqlite3_stmt* raw = nullptr;
    check(sqlite3_prepare_v2(db.get(),
        "INSERT OR REPLACE INTO processes(pid,name,cores,flop) VALUES(?,?,?,?)", -1, &raw, nullptr));
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    check(sqlite3_bind_int(raw, 1, getpid()));
    check(sqlite3_bind_text(raw, 2, name.c_str(), -1, SQLITE_TRANSIENT));
    check(sqlite3_bind_int(raw, 3, static_cast<int>(cores)));
    check(sqlite3_bind_text(raw, 4, flop.c_str(), -1, SQLITE_TRANSIENT));
    const int result = sqlite3_step(raw);
    if (result != SQLITE_DONE) check(result);
    registered = true;
}

Registry::~Registry() {
    if (!registered) return;
    try {
        exec(("DELETE FROM processes WHERE pid=" + std::to_string(getpid())).c_str());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
}

void Registry::status() {
    std::cout << "pid\tname\tcores\tflop\tstarted_at\n";
    check(sqlite3_exec(db.get(), "SELECT pid,name,cores,flop,started_at FROM processes ORDER BY pid",
        [](void*, int count, char** fields, char**) {
            for (int i = 0; i < count; ++i)
                std::cout << (i ? "\t" : "") << fields[i];
            std::cout << '\n';
            return 0;
        }, nullptr, nullptr));
}
