#pragma once

#include "db_backend.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <iostream>
#include <regex>
#include <sqlite3.h>
#include <utility>

class SQLiteBackend : public DBBackend {
public:
    explicit SQLiteBackend(const std::string& path) {
        int rc = sqlite3_open(path.c_str(), &db_);
        if (rc != SQLITE_OK) std::cerr << "SQLite connection failed: " << sqlite3_errmsg(db_) << "\n";
    }

    ~SQLiteBackend() override {
        if (db_) sqlite3_close(db_);
    }

    SQLiteBackend(const SQLiteBackend&) = delete;
    SQLiteBackend& operator=(const SQLiteBackend&) = delete;

    bool connected() const { return db_ && sqlite3_errcode(db_) == SQLITE_OK; }
    std::string error_message() const { return db_ ? sqlite3_errmsg(db_) : "SQLite connection allocation failed"; }

    RunResult run_query(const std::string& sql, bool lock_join) override {
        std::string query = sql;
        if (lock_join) {
            query = std::regex_replace(query, std::regex(R"(\bINNER\s+JOIN\b)", std::regex::icase), "CROSS JOIN");
            std::regex join_re(R"((\b(?:LEFT|RIGHT|FULL|OUTER|CROSS|NATURAL)\s+)?\bJOIN\b)",
                               std::regex::icase);
            std::string locked_query;
            size_t last = 0;
            for (std::sregex_iterator it(query.begin(), query.end(), join_re), end; it != end; ++it) {
                size_t position = static_cast<size_t>(it->position());
                locked_query += query.substr(last, position - last);
                locked_query += (*it)[1].matched ? (*it)[0].str() : "CROSS JOIN";
                last = position + static_cast<size_t>(it->length());
            }
            locked_query += query.substr(last);
            query = std::move(locked_query);
        }

        auto start = std::chrono::high_resolution_clock::now();
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, query.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << "  [SQL Error] " << sqlite3_errmsg(db_) << "\n";
            return {-1.0, -1};
        }
        int rows = 0;
        int rc;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) ++rows;
        auto end = std::chrono::high_resolution_clock::now();
        if (rc != SQLITE_DONE) {
            std::cerr << "  [SQL Error] " << sqlite3_errmsg(db_) << "\n";
            sqlite3_finalize(stmt);
            return {-1.0, -1};
        }
        sqlite3_finalize(stmt);
        return {std::chrono::duration<double, std::milli>(end - start).count(), rows};
    }

    bool exec(const std::string& sql) override {
        char* error = nullptr;
        int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error);
        if (rc != SQLITE_OK) {
            std::cerr << "  [SQL Error] " << (error ? error : sqlite3_errmsg(db_)) << "\n";
            sqlite3_free(error);
            return false;
        }
        return true;
    }

    Telemetry query_telemetry(const std::string& temp_table) override {
        std::string sql = "SELECT COUNT(*), COALESCE(MIN(agg_val),0), COALESCE(MAX(agg_val),0) FROM " +
                          quote_identifier(temp_table) + ";";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << "  [Telemetry Error] " << sqlite3_errmsg(db_) << "\n";
            return {};
        }
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            std::cerr << "  [Telemetry Error] " << sqlite3_errmsg(db_) << "\n";
            sqlite3_finalize(stmt);
            return {};
        }
        Telemetry result;
        result.rows = sqlite3_column_int64(stmt, 0);
        result.min_v = column_string(stmt, 1);
        result.max_v = column_string(stmt, 2);
        result.ok = true;
        sqlite3_finalize(stmt);
        return result;
    }

    long long get_table_rows(const std::string& tbl) override {
        std::string sql = "SELECT COUNT(*) FROM " + quote_identifier(tbl) + ";";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            std::cerr << "  [Catalog Error] " << sqlite3_errmsg(db_) << "\n";
            return -1;
        }
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            std::cerr << "  [Catalog Error] " << sqlite3_errmsg(db_) << "\n";
            sqlite3_finalize(stmt);
            return -1;
        }
        long long rows = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
        return rows;
    }

    bool has_btree_index(const std::string& tbl, const std::string& col) override {
        std::string sql = "PRAGMA index_list(" + quote_identifier(tbl) + ");";
        sqlite3_stmt* indexes = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &indexes, nullptr) != SQLITE_OK) {
            std::cerr << "  [Catalog Error] " << sqlite3_errmsg(db_) << "\n";
            return false;
        }
        while (sqlite3_step(indexes) == SQLITE_ROW) {
            std::string index_name = column_string(indexes, 1);
            sqlite3_stmt* columns = nullptr;
            std::string info_sql = "PRAGMA index_info(" + quote_identifier(index_name) + ");";
            if (sqlite3_prepare_v2(db_, info_sql.c_str(), -1, &columns, nullptr) != SQLITE_OK) {
                std::cerr << "  [Catalog Error] " << sqlite3_errmsg(db_) << "\n";
                sqlite3_finalize(indexes);
                return false;
            }
            while (sqlite3_step(columns) == SQLITE_ROW) {
                std::string indexed_col = column_string(columns, 2);
                if (same_identifier(indexed_col, col)) {
                    sqlite3_finalize(columns);
                    sqlite3_finalize(indexes);
                    return true;
                }
            }
            sqlite3_finalize(columns);
        }
        sqlite3_finalize(indexes);
        return false;
    }

    double explain_cost(const std::string&) override {
        return std::numeric_limits<double>::infinity();
    }

    const Dialect& dialect() const override {
        static const Dialect value{"AS MATERIALIZED", "", false};
        return value;
    }

    std::string name() const override { return "SQLite"; }

private:
    static std::string quote_identifier(const std::string& identifier) {
        std::string quoted = "\"";
        for (char ch : identifier) {
            if (ch == '"') quoted += '"';
            quoted += ch;
        }
        quoted += '"';
        return quoted;
    }

    static std::string column_string(sqlite3_stmt* stmt, int column) {
        const unsigned char* text = sqlite3_column_text(stmt, column);
        return text ? reinterpret_cast<const char*>(text) : "0";
    }

    static bool same_identifier(const std::string& lhs, const std::string& rhs) {
        return lhs.size() == rhs.size() && std::equal(lhs.begin(), lhs.end(), rhs.begin(),
            [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    }

    sqlite3* db_ = nullptr;
};
