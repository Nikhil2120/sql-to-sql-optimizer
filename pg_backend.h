#pragma once

#include "db_backend.h"

#include <chrono>
#include <iostream>
#include <libpq-fe.h>
#include <regex>

class PostgresBackend : public DBBackend {
public:
    explicit PostgresBackend(const std::string& conninfo) : conn_(PQconnectdb(conninfo.c_str())) {}
    ~PostgresBackend() override {
        if (conn_) PQfinish(conn_);
    }

    PostgresBackend(const PostgresBackend&) = delete;
    PostgresBackend& operator=(const PostgresBackend&) = delete;

    bool connected() const {
        return conn_ && PQstatus(conn_) == CONNECTION_OK;
    }

    std::string error_message() const {
        return conn_ ? PQerrorMessage(conn_) : "PostgreSQL connection allocation failed";
    }

    RunResult run_query(const std::string& sql, bool lock_join) override {
        if (!exec("BEGIN;")) return {-1.0, -1};
        if (lock_join && !exec(dialect().join_lock_kw)) {
            exec("ROLLBACK;");
            return {-1.0, -1};
        }

        auto start = std::chrono::high_resolution_clock::now();
        PGresult* res = PQexec(conn_, sql.c_str());
        auto end = std::chrono::high_resolution_clock::now();
        if (!res || PQresultStatus(res) != PGRES_TUPLES_OK) {
            std::cerr << "  [SQL Error] " << PQerrorMessage(conn_) << "\n";
            if (res) PQclear(res);
            exec("ROLLBACK;");
            return {-1.0, -1};
        }
        int rows = PQntuples(res);
        PQclear(res);
        if (!exec("COMMIT;")) return {-1.0, -1};
        return {std::chrono::duration<double, std::milli>(end - start).count(), rows};
    }

    bool exec(const std::string& sql) override {
        PGresult* res = PQexec(conn_, sql.c_str());
        if (!res || (PQresultStatus(res) != PGRES_COMMAND_OK &&
                     PQresultStatus(res) != PGRES_TUPLES_OK)) {
            std::cerr << "  [SQL Error] " << PQerrorMessage(conn_) << "\n";
            if (res) PQclear(res);
            return false;
        }
        PQclear(res);
        return true;
    }

    Telemetry query_telemetry(const std::string& temp_table) override {
        std::string sql = "SELECT COUNT(*), COALESCE(MIN(agg_val),0), COALESCE(MAX(agg_val),0) FROM " +
                          temp_table + ";";
        PGresult* res = PQexec(conn_, sql.c_str());
        if (!res || PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1) {
            std::cerr << "  [Telemetry Error] " << PQerrorMessage(conn_) << "\n";
            if (res) PQclear(res);
            return {};
        }
        Telemetry result;
        result.rows = std::stoll(PQgetvalue(res, 0, 0));
        result.min_v = PQgetvalue(res, 0, 1);
        result.max_v = PQgetvalue(res, 0, 2);
        result.ok = true;
        PQclear(res);
        return result;
    }

    long long get_table_rows(const std::string& tbl) override {
        PGresult* res = PQexec(conn_, ("SELECT COUNT(*) FROM " + tbl + ";").c_str());
        if (!res || PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1) {
            std::cerr << "  [Catalog Error] " << PQerrorMessage(conn_) << "\n";
            if (res) PQclear(res);
            return -1;
        }
        long long rows = std::stoll(PQgetvalue(res, 0, 0));
        PQclear(res);
        return rows;
    }

    bool has_btree_index(const std::string& tbl, const std::string& col) override {
        std::string sql = "SELECT 1 FROM pg_indexes WHERE schemaname = 'public' AND tablename = '" + tbl +
                          "' AND indexdef LIKE '%(" + col + ")%';";
        PGresult* res = PQexec(conn_, sql.c_str());
        if (!res || PQresultStatus(res) != PGRES_TUPLES_OK) {
            std::cerr << "  [Catalog Error] " << PQerrorMessage(conn_) << "\n";
            if (res) PQclear(res);
            return false;
        }
        bool found = PQntuples(res) > 0;
        PQclear(res);
        return found;
    }

    double explain_cost(const std::string& sql) override {
        if (!exec("BEGIN;") || !exec(dialect().join_lock_kw)) {
            exec("ROLLBACK;");
            return std::numeric_limits<double>::infinity();
        }
        PGresult* res = PQexec(conn_, ("EXPLAIN (FORMAT JSON) " + sql).c_str());
        if (!res || PQresultStatus(res) != PGRES_TUPLES_OK) {
            std::cerr << "  [EXPLAIN Error] " << PQerrorMessage(conn_) << "\n";
            if (res) PQclear(res);
            exec("ROLLBACK;");
            return std::numeric_limits<double>::infinity();
        }
        std::string plan = PQgetvalue(res, 0, 0);
        PQclear(res);
        exec("ROLLBACK;");

        std::smatch match;
        std::regex cost_re(R"("Total Cost"\s*:\s*([0-9]+(?:\.[0-9]+)?))");
        if (!std::regex_search(plan, match, cost_re)) {
            std::cerr << "  [EXPLAIN Error] Could not read Total Cost from PostgreSQL plan.\n";
            return std::numeric_limits<double>::infinity();
        }
        return std::stod(match[1]);
    }

    const Dialect& dialect() const override {
        static const Dialect value{"AS MATERIALIZED", "SET LOCAL join_collapse_limit = 1;", true};
        return value;
    }

    std::string name() const override { return "PostgreSQL"; }

private:
    PGconn* conn_ = nullptr;
};
