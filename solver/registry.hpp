#pragma once

#include <memory>
#include <string>
#include <sqlite3.h>

class Registry {
public:
    explicit Registry(const std::string& path);
    ~Registry();
    void start(const std::string& name, unsigned cores, const std::string& flop);
    void status();

private:
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
    bool registered = false;

    void check(int result) const;
    void exec(const char* sql) const;
};
