#pragma once

#include <limits>
#include <string>

struct RunResult {
    double ms;
    int rows;
};

struct Telemetry {
    long long rows = 0;
    std::string min_v;
    std::string max_v;
    bool ok = false;
};

struct Dialect {
    std::string materialized_kw;
    std::string join_lock_kw;
    bool supports_explain_cost;
};

class DBBackend {
public:
    virtual ~DBBackend() = default;
    virtual RunResult run_query(const std::string& sql, bool lock_join) = 0;
    virtual bool exec(const std::string& sql) = 0;
    virtual Telemetry query_telemetry(const std::string& temp_table) = 0;
    virtual long long get_table_rows(const std::string& tbl) = 0;
    virtual bool has_btree_index(const std::string& tbl, const std::string& col) = 0;
    virtual double explain_cost(const std::string& sql) = 0;
    virtual const Dialect& dialect() const = 0;
    virtual std::string name() const = 0;
};
