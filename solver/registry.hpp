#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <sqlite3.h>

enum class JobOutcome { Done, Interrupted, Rejected };

struct SolveJob {
    std::string flop;
    std::int64_t pot, p1stack, p2stack;
};

class Registry {
public:
    explicit Registry(const std::string& path);
    ~Registry();
    void start(const std::string& name, unsigned cores, const std::string& flop);
    void status();
    void worker(const std::string& queue, const std::string& name, unsigned cores);
    void send(int pid, std::string signal);
    std::string control() const;
    std::optional<SolveJob> claim();
    void release(JobOutcome outcome);

private:
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
    bool registered = false;
    bool active = false;

    void exec(const char* sql) const;
    void transaction(const std::function<void()>& body);
};
