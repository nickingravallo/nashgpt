#include "registry.hpp"

#include <cerrno>
#include <cctype>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void check(sqlite3* db, int result) {
    if (result != SQLITE_OK)
        throw std::runtime_error(std::string("Process registry: ") + sqlite3_errmsg(db));
}

class Statement {
    sqlite3* db;
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt{nullptr, sqlite3_finalize};

public:
    Statement(sqlite3* connection, const char* sql) : db(connection) {
        sqlite3_stmt* raw = nullptr;
        check(db, sqlite3_prepare_v2(db, sql, -1, &raw, nullptr));
        stmt.reset(raw);
    }
    void bind(int i, int value) {
        check(db, sqlite3_bind_int(stmt.get(), i, value));
    }
    void bind(int i, const std::string& value) {
        check(db, sqlite3_bind_text(stmt.get(), i, value.c_str(), -1, SQLITE_TRANSIENT));
    }
    bool step() {
        int result = sqlite3_step(stmt.get());
        if (result != SQLITE_ROW && result != SQLITE_DONE) check(db, result);
        return result == SQLITE_ROW;
    }
    std::string text(int i) const {
        return reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), i));
    }
    std::int64_t number(int i) const {
        return sqlite3_column_int64(stmt.get(), i);
    }
};
}

void Registry::exec(const char* sql) const {
    check(db.get(), sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr));
}

void Registry::transaction(const std::function<void()>& body) {
    exec("BEGIN IMMEDIATE");
    try {
        body();
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(db.get(), "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

Registry::Registry(const std::string& path) {
    sqlite3* connection = nullptr;
    const int result = sqlite3_open(path.c_str(), &connection);
    db.reset(connection);
    check(connection, result);
    check(connection, sqlite3_busy_timeout(connection, 5000));
    check(connection, sqlite3_create_function(connection, "pid_gone", 1, SQLITE_UTF8, nullptr,
        [](sqlite3_context* context, int, sqlite3_value** args) {
            const int pid = sqlite3_value_int(args[0]);
            sqlite3_result_int(context, kill(pid, 0) == -1 && errno == ESRCH);
        }, nullptr, nullptr));
    check(connection, sqlite3_create_function(connection, "own_pid", 0, SQLITE_UTF8, nullptr,
        [](sqlite3_context* context, int, sqlite3_value**) {
            sqlite3_result_int(context, getpid());
        }, nullptr, nullptr));
    exec("PRAGMA foreign_keys = ON");
    exec(R"(
        CREATE TABLE IF NOT EXISTS processes (
            pid INTEGER PRIMARY KEY CHECK(pid BETWEEN 1 AND 2147483647),
            name TEXT NOT NULL DEFAULT 'turbofire' CHECK(length(name) > 0),
            cores INTEGER NOT NULL CHECK(typeof(cores) = 'integer' AND cores > 0),
            flop TEXT NOT NULL CHECK(length(flop) = 6),
            started_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
        );
        CREATE TABLE IF NOT EXISTS signals (
            pid INTEGER PRIMARY KEY REFERENCES processes(pid) ON DELETE CASCADE,
            signal TEXT NOT NULL DEFAULT 'GO' COLLATE NOCASE
                CHECK(signal IN ('GO','PAUSE','STOP','FINISH'))
        );
        DELETE FROM processes WHERE pid_gone(pid);
    )");
}

void Registry::start(const std::string& name, unsigned cores, const std::string& flop) {
    Statement insert(db.get(), "INSERT OR REPLACE INTO processes(pid,name,cores,flop) VALUES(own_pid(),?,?,?)");
    insert.bind(1, name);
    insert.bind(2, static_cast<int>(cores));
    insert.bind(3, flop);
    insert.step();
    registered = true;
}

Registry::~Registry() {
    if (!registered) return;
    try {
        if (active) release(JobOutcome::Interrupted);
        exec("DELETE FROM processes WHERE pid=own_pid()");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
}

void Registry::status() {
    std::cout << "pid\tname\tcores\tflop\tstarted_at\tsignal\n";
    check(db.get(), sqlite3_exec(db.get(), R"(
        SELECT pid,name,cores,flop,started_at,coalesce(signal,'-')
        FROM processes LEFT JOIN signals USING(pid) ORDER BY pid
    )", [](void*, int count, char** fields, char**) {
            for (int i = 0; i < count; ++i)
                std::cout << (i ? "\t" : "") << fields[i];
            std::cout << '\n';
            return 0;
        }, nullptr, nullptr));
}

void Registry::worker(const std::string& queue, const std::string& name, unsigned cores) {
    Statement attach(db.get(), "ATTACH DATABASE ? AS queue");
    attach.bind(1, queue);
    attach.step();
    transaction([&] {
        exec(R"(
            SELECT flop,pot,p1stack,p2stack,status FROM queue.solves LIMIT 0;
            CREATE TABLE IF NOT EXISTS queue.solve_claims (
                pid INTEGER PRIMARY KEY,
                flop TEXT NOT NULL, pot INTEGER NOT NULL, p1stack INTEGER NOT NULL, p2stack INTEGER NOT NULL,
                UNIQUE(flop,pot,p1stack,p2stack)
            );
            CREATE INDEX IF NOT EXISTS queue.pending_solves ON solves(status) WHERE status='';
            CREATE TEMP TABLE abandoned(pid INTEGER PRIMARY KEY);
            CREATE TEMP TABLE rejected AS SELECT flop,pot,p1stack,p2stack FROM queue.solves LIMIT 0;
        )");
        start(name, cores, "------");
        exec("INSERT INTO signals(pid) VALUES(own_pid())");
    });
}

void Registry::send(int pid, std::string signal) {
    for (auto& c : signal) c = std::toupper(static_cast<unsigned char>(c));
    if (signal != "GO" && signal != "PAUSE" && signal != "STOP" && signal != "FINISH")
        throw std::invalid_argument("Expected GO, PAUSE, STOP or FINISH");
    Statement update(db.get(), "UPDATE signals SET signal=? WHERE pid=?2 OR ?2=0");
    update.bind(1, signal);
    update.bind(2, pid);
    update.step();
    if (!sqlite3_changes(db.get())) throw std::runtime_error("No matching worker");
}

std::string Registry::control() const {
    Statement query(db.get(), "SELECT upper(signal) FROM signals WHERE pid=own_pid()");
    return query.step() ? query.text(0) : "STOP";
}

std::optional<SolveJob> Registry::claim() {
    if (active) throw std::logic_error("Worker already has a solve");
    std::optional<SolveJob> job;
    transaction([&] {
        if (control() != "GO") return;
        exec(R"(
            DELETE FROM abandoned;
            INSERT INTO abandoned SELECT pid FROM queue.solve_claims WHERE pid_gone(pid) OR pid=own_pid();
            UPDATE queue.solves SET status='' WHERE status='INP' AND (flop,pot,p1stack,p2stack) IN (
                SELECT flop,pot,p1stack,p2stack FROM queue.solve_claims WHERE pid IN abandoned
            );
            DELETE FROM queue.solve_claims WHERE pid IN abandoned;
            DELETE FROM processes WHERE pid_gone(pid);
            INSERT INTO queue.solve_claims(pid,flop,pot,p1stack,p2stack)
                SELECT own_pid(),flop,pot,p1stack,p2stack FROM queue.solves
                WHERE status='' AND (flop,pot,p1stack,p2stack) NOT IN
                    (SELECT flop,pot,p1stack,p2stack FROM rejected)
                ORDER BY rowid LIMIT 1;
        )");
        if (!sqlite3_changes(db.get())) return;
        exec(R"(
            UPDATE queue.solves SET status='INP' WHERE status='' AND (flop,pot,p1stack,p2stack) =
                (SELECT flop,pot,p1stack,p2stack FROM queue.solve_claims WHERE pid=own_pid());
        )");
        if (sqlite3_changes(db.get()) != 1) throw std::runtime_error("Cannot claim solve");
        Statement row(db.get(), "SELECT flop,pot,p1stack,p2stack FROM queue.solve_claims WHERE pid=own_pid()");
        if (!row.step()) throw std::runtime_error("Missing solve claim");
        job = SolveJob{row.text(0), row.number(1), row.number(2), row.number(3)};
        Statement update(db.get(), "UPDATE processes SET flop=? WHERE pid=own_pid()");
        update.bind(1, job->flop);
        update.step();
    });
    active = job.has_value();
    return job;
}

void Registry::release(JobOutcome outcome) {
    if (!active) throw std::logic_error("Worker has no solve");
    transaction([&] {
        Statement update(db.get(), R"(
            UPDATE queue.solves SET status=? WHERE status='INP' AND (flop,pot,p1stack,p2stack) =
                (SELECT flop,pot,p1stack,p2stack FROM queue.solve_claims WHERE pid=own_pid())
        )");
        update.bind(1, outcome == JobOutcome::Done ? "DONE" : "");
        update.step();
        if (sqlite3_changes(db.get()) != 1) throw std::runtime_error("Lost solve claim");
        if (outcome == JobOutcome::Rejected)
            exec("INSERT INTO rejected SELECT flop,pot,p1stack,p2stack FROM queue.solve_claims WHERE pid=own_pid()");
        exec("DELETE FROM queue.solve_claims WHERE pid=own_pid(); UPDATE processes SET flop='------' WHERE pid=own_pid()");
    });
    active = false;
}
