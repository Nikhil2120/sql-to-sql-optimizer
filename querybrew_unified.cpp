#include <iostream>
#include <string>
#include <vector>
#include <regex>
#include <sstream>
#include <cmath>
#include <limits>
#include <cctype>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <unordered_set>
#include <memory>

#include "db_backend.h"
#include "pg_backend.h"
#include "sqlite_backend.h"

using namespace std;

string normalize_sql(const string& sql) {
    string normalized;
    normalized.reserve(sql.size());
    char quote = '\0';
    bool pending_space = false;

    for (size_t i = 0; i < sql.size(); ++i) {
        char ch = sql[i];
        if (quote != '\0') {
            normalized += ch;
            if (ch == quote) {
                if (i + 1 < sql.size() && sql[i + 1] == quote) {
                    normalized += sql[++i];
                } else {
                    quote = '\0';
                }
            } else if (ch == '\\' && quote == '\'' && i + 1 < sql.size()) {
                normalized += sql[++i];
            }
            continue;
        }

        if (ch == '\'' || ch == '"') {
            if (pending_space && !normalized.empty()) normalized += ' ';
            pending_space = false;
            quote = ch;
            normalized += ch;
        } else if (isspace(static_cast<unsigned char>(ch))) {
            pending_space = true;
        } else {
            if (pending_space && !normalized.empty()) normalized += ' ';
            pending_space = false;
            normalized += ch;
        }
    }

    size_t st = normalized.find_first_not_of(" ");
    size_t en = normalized.find_last_not_of(" ;");
    return (st == string::npos || en == string::npos || en < st) ? "" : normalized.substr(st, en - st + 1);
}

bool same_identifier(const string& lhs, const string& rhs) {
    return lhs.size() == rhs.size() && equal(lhs.begin(), lhs.end(), rhs.begin(),
        [](unsigned char a, unsigned char b) { return tolower(a) == tolower(b); });
}

// ==========================================
// 2. OPERATOR DAG (VANILLA + SELECTIVE FOLDING)
// ==========================================
enum class OpType { SCAN, MAGIC_SET, JOIN, GROUP_BY, SORT };

struct DAGNode {
    int id;
    string name;
    OpType type;
    vector<int> inputs;
    int out_degree = 0;

    string table, select_list, join_cond, where_cond, group_by, order_by;
    string left_alias = "l", right_alias = "r";
};

class OperatorDAG {
public:
    vector<DAGNode> nodes;
    int root_id = -1;

    int add_node(DAGNode n) {
        n.id = (int)nodes.size();
        for (int in_id : n.inputs) nodes[in_id].out_degree++;
        nodes.push_back(n);
        root_id = n.id;
        return n.id;
    }

    void print_dag() const {
        cout << "\n--- Operator DAG ---\n";
        for (const auto& n : nodes) {
            cout << "  [" << n.id << "] " << setw(14) << left << n.name
                 << " | out_degree: " << n.out_degree
                 << (n.out_degree > 1 ? "  <-- SHARED" : "") << "\n";
        }
    }

    void topo_dfs(int u, vector<bool>& vis, vector<int>& order) const {
        vis[u] = true;
        for (int v : nodes[u].inputs) if (!vis[v]) topo_dfs(v, vis, order);
        order.push_back(u);
    }

    // Vanilla QueryBrew: 1 MATERIALIZED CTE per operator
    string emit_vanilla_cte(const Dialect& dialect) const {
        vector<bool> vis(nodes.size(), false);
        vector<int> order;
        topo_dfs(root_id, vis, order);

        stringstream ss;
        ss << "WITH ";
        for (size_t i = 0; i < order.size(); ++i) {
            const auto& n = nodes[order[i]];
            ss << n.name << " " << dialect.materialized_kw << " (\n    ";
            if (n.type == OpType::SCAN) {
                ss << "SELECT " << n.select_list << " FROM " << n.table;
                if (!n.where_cond.empty()) ss << " WHERE " << n.where_cond;
            } else if (n.type == OpType::MAGIC_SET) {
                ss << "SELECT DISTINCT " << n.select_list << " FROM " << nodes[n.inputs[0]].name;
            } else if (n.type == OpType::JOIN) {
                ss << "SELECT " << n.select_list << " FROM " << nodes[n.inputs[0]].name << " " << n.left_alias
                   << " JOIN " << nodes[n.inputs[1]].name << " " << n.right_alias << " ON " << n.join_cond;
                if (!n.where_cond.empty()) ss << " WHERE " << n.where_cond;
            } else if (n.type == OpType::GROUP_BY) {
                ss << "SELECT " << n.select_list << " FROM " << nodes[n.inputs[0]].name << " GROUP BY " << n.group_by;
            } else if (n.type == OpType::SORT) {
                ss << "SELECT " << n.select_list << " FROM " << nodes[n.inputs[0]].name << " ORDER BY " << n.order_by;
            }
            ss << "\n)" << (i + 1 < order.size() ? ",\n" : "\n");
        }
        ss << "SELECT * FROM " << nodes[root_id].name << ";";
        return ss.str();
    }

    string resolve_source(int id, const vector<bool>& is_cte) const {
        if (is_cte[id]) return nodes[id].name;
        const auto& n = nodes[id];
        if (n.type == OpType::SCAN && n.where_cond.empty()) return n.table;
        return "(" + build_expr(id, is_cte) + ")";
    }

    string build_expr(int id, const vector<bool>& is_cte) const {
        const auto& n = nodes[id];
        stringstream ss;
        if (n.type == OpType::SCAN) {
            ss << "SELECT " << n.select_list << " FROM " << n.table;
            if (!n.where_cond.empty()) ss << " WHERE " << n.where_cond;
        } else if (n.type == OpType::MAGIC_SET) {
            ss << "SELECT DISTINCT " << n.select_list << " FROM " << resolve_source(n.inputs[0], is_cte);
        } else if (n.type == OpType::JOIN) {
            ss << "SELECT " << n.select_list << " FROM " << resolve_source(n.inputs[0], is_cte) << " " << n.left_alias
               << " JOIN " << resolve_source(n.inputs[1], is_cte) << " " << n.right_alias << " ON " << n.join_cond;
            if (!n.where_cond.empty()) ss << " WHERE " << n.where_cond;
        } else if (n.type == OpType::GROUP_BY) {
            const auto& child = nodes[n.inputs[0]];
            if (!is_cte[child.id] && child.type == OpType::JOIN) {
                ss << "SELECT " << n.select_list << " FROM " << resolve_source(child.inputs[0], is_cte) << " " << child.left_alias
                   << " JOIN " << resolve_source(child.inputs[1], is_cte) << " " << child.right_alias << " ON " << child.join_cond;
                if (!child.where_cond.empty()) ss << " WHERE " << child.where_cond;
                ss << " GROUP BY " << n.group_by;
            } else {
                ss << "SELECT " << n.select_list << " FROM " << resolve_source(n.inputs[0], is_cte)
                   << " GROUP BY " << n.group_by;
            }
        } else if (n.type == OpType::SORT) {
            const auto& child = nodes[n.inputs[0]];
            if (!is_cte[child.id] && child.type == OpType::GROUP_BY) {
                ss << build_expr(child.id, is_cte) << " ORDER BY " << n.order_by;
            } else {
                ss << "SELECT " << n.select_list << " FROM " << resolve_source(n.inputs[0], is_cte)
                   << " ORDER BY " << n.order_by;
            }
        }
        return ss.str();
    }

    // Selective CTE Folding: only materialize shared nodes (out_degree > 1) or Magic Sets
    string emit_folded_sql(const Dialect& dialect) const {
        vector<bool> vis(nodes.size(), false);
        vector<int> order;
        topo_dfs(root_id, vis, order);

        vector<bool> is_cte(nodes.size(), false);
        vector<int> cte_ids;
        for (int id : order) {
            if (nodes[id].out_degree > 1 || nodes[id].type == OpType::MAGIC_SET) {
                is_cte[id] = true;
                cte_ids.push_back(id);
            }
        }

        stringstream ss;
        if (!cte_ids.empty()) {
            ss << "WITH ";
            for (size_t i = 0; i < cte_ids.size(); ++i) {
                int id = cte_ids[i];
                ss << nodes[id].name << " " << dialect.materialized_kw << " (\n    "
                   << build_expr(id, is_cte) << "\n)"
                   << (i + 1 < cte_ids.size() ? ",\n" : "\n");
            }
        }
        ss << build_expr(root_id, is_cte) << ";";
        return ss.str();
    }
};

// ==========================================
// 3. AUTO-DISPATCHER: PARSE & OPTIMIZE ANY SQL
// ==========================================
void process_sql(DBBackend& db, const string& raw_sql) {
    string sql = raw_sql;
    smatch m;
    auto speedup = [](double base, double cur) {
        return (base > 0.0 && cur > 0.0) ? base / cur : 0.0;
    };

    // ---------------------------------------------------------
    // CASE 0: Three-table join with a correlated aggregate
    // ---------------------------------------------------------
    regex combined_re(
        R"(SELECT\s+((?:\w+\.)?\w+)\s*,\s*COUNT\s*\(\s*\*\s*\)\s+FROM\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+JOIN\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+ON\s+([\s\S]+?)\s+JOIN\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+ON\s+([\s\S]+?)\s+WHERE\s+(?:([\s\S]+?)\s+AND\s+)?((?:\w+\.)?\w+)\s*([<>]=?|=)\s*\(\s*SELECT\s+(\w+)\s*\(\s*(?:\w+\.)?(\w+)\s*\)\s+FROM\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+WHERE\s+([\s\S]+?)\s*\)\s+GROUP\s+BY\s+((?:\w+\.)?\w+)(?:\s+ORDER\s+BY\s+((?:\w+\.)?\w+))?(?:\s*;\s*)?$)",
        regex::icase
    );
    if (regex_search(sql, m, combined_re)) {
        string group_expr = m[1], t1 = m[2], a1 = m[3].matched ? m[3].str() : m[2].str();
        string t2 = m[4], a2 = m[5].matched ? m[5].str() : m[4].str(), on2 = m[6];
        string t3 = m[7], a3 = m[8].matched ? m[8].str() : m[7].str(), on3 = m[9];
        string extra_where = m[10], cmp_expr = m[11], cmp_op = m[12];
        string agg_fn = m[13], agg_col = m[14], inner_tbl = m[15];
        string inner_alias = m[16].matched ? m[16].str() : m[15].str();
        string corr_where = m[17], group_by_expr = m[18], order_expr = m[19];

        auto split_ref = [](const string& ref, const string& default_alias) {
            size_t dot = ref.rfind('.');
            return dot == string::npos
                ? make_pair(default_alias, ref)
                : make_pair(ref.substr(0, dot), ref.substr(dot + 1));
        };
        auto [group_alias, group_col] = split_ref(group_expr, a1);
        auto [cmp_alias, cmp_col] = split_ref(cmp_expr, a1);
        auto [group_by_alias, group_by_col] = split_ref(group_by_expr, a1);
        string order_col = order_expr.empty() ? "" : split_ref(order_expr, "").second;

        vector<pair<string, string>> corr_cols;
        const vector<string> outer_aliases = {a1, a2, a3};
        for (const string& outer_alias : outer_aliases) {
            regex alias_col_re("\\b" + outer_alias + R"(\.(\w+)\b)", regex::icase);
            for (sregex_iterator it(corr_where.begin(), corr_where.end(), alias_col_re), end; it != end; ++it) {
                string col = (*it)[1];
                bool already_seen = any_of(corr_cols.begin(), corr_cols.end(), [&](const auto& entry) {
                    return same_identifier(entry.first, outer_alias) && same_identifier(entry.second, col);
                });
                if (!already_seen) corr_cols.emplace_back(outer_alias, col);
            }
        }

        if (!corr_cols.empty() && same_identifier(group_alias, group_by_alias) &&
            same_identifier(group_col, group_by_col)) {
            cout << "\n[Engine] Detected: Three-Table Join + Correlated Aggregate -> "
                    "EXPLAIN Calibration + Selective CTE Folding + Adaptive Checkpoints\n";

            auto join_source = [&](bool reverse) {
                string alias1 = a1 == t1 ? "" : " " + a1;
                string alias2 = a2 == t2 ? "" : " " + a2;
                string alias3 = a3 == t3 ? "" : " " + a3;
                if (!reverse) {
                    return t1 + alias1 + " JOIN " + t2 + alias2 + " ON " + on2 +
                           " JOIN " + t3 + alias3 + " ON " + on3;
                }
                return t1 + alias1 + " JOIN " + t3 + alias3 + " ON " + on3 +
                       " JOIN " + t2 + alias2 + " ON " + on2;
            };
            string where_clause = (extra_where.empty() ? "" : extra_where + " AND ") +
                cmp_expr + " " + cmp_op + " (SELECT " + agg_fn + "(" + agg_col + ") FROM " +
                inner_tbl + (inner_alias == inner_tbl ? "" : " " + inner_alias) +
                " WHERE " + corr_where + ")";
            auto full_query = [&](bool reverse) {
                return "SELECT " + group_expr + ", COUNT(*) FROM " + join_source(reverse) +
                    " WHERE " + where_clause + " GROUP BY " + group_by_expr +
                    (order_expr.empty() ? "" : " ORDER BY " + order_expr) + ";";
            };

            double cost_23 = numeric_limits<double>::infinity();
            double cost_32 = numeric_limits<double>::infinity();
            if (db.dialect().supports_explain_cost) {
                cost_23 = db.explain_cost(full_query(false));
                cost_32 = db.explain_cost(full_query(true));
            }
            bool reverse_join_order = false;
            if (!db.dialect().supports_explain_cost ||
                (!isfinite(cost_23) && !isfinite(cost_32))) {
                regex col_re2("\\b" + a2 + R"(\.(\w+))", regex::icase);
                regex col_re3("\\b" + a3 + R"(\.(\w+))", regex::icase);
                smatch col_match2, col_match3;
                string c2 = regex_search(on2, col_match2, col_re2) ? col_match2[1].str() : "";
                string c3 = regex_search(on3, col_match3, col_re3) ? col_match3[1].str() : "";
                long long n1 = db.get_table_rows(t1);
                long long n2 = db.get_table_rows(t2);
                long long n3 = db.get_table_rows(t3);
                if (n1 >= 0 && n2 >= 0 && n3 >= 0) {
                    bool idx2 = !c2.empty() && db.has_btree_index(t2, c2);
                    bool idx3 = !c3.empty() && db.has_btree_index(t3, c3);
                    double aware_2 = idx2 ? n1 * log2(max(2LL, n2)) * 1.5 : n1 + n2;
                    double aware_3 = idx3 ? n1 * log2(max(2LL, n3)) * 1.5 : n1 + n3;
                    reverse_join_order = aware_3 < aware_2;
                    cout << "  [Catalog] " << t1 << ": " << n1 << " rows\n";
                    cout << "  [Catalog] " << t2 << ": " << n2 << " rows | Index(" << c2
                         << "): " << (idx2 ? "YES" : "NO") << "\n";
                    cout << "  [Catalog] " << t3 << ": " << n3 << " rows | Index(" << c3
                         << "): " << (idx3 ? "YES" : "NO") << "\n";
                    cout << "  [Calibration] Catalog cost: " << aware_2
                         << " | swapped: " << aware_3
                         << " | selected: " << (reverse_join_order ? "t1-t3-t2" : "t1-t2-t3") << "\n";
                } else {
                    cerr << "  [Catalog Error] Could not estimate join order; retaining input order.\n";
                }
            } else {
                reverse_join_order = cost_32 < cost_23;
                if (!isfinite(cost_23) && isfinite(cost_32)) reverse_join_order = true;
                cout << "  [EXPLAIN] Input order cost: " << cost_23
                     << " | swapped order cost: " << cost_32
                     << " | selected: " << (reverse_join_order ? "t1-t3-t2" : "t1-t2-t3") << "\n";
            }

            vector<pair<string, string>> fields = {
                {group_alias + "." + group_col, "qb_group"},
                {cmp_alias + "." + cmp_col, "qb_cmp"}
            };
            vector<string> corr_names;
            for (size_t i = 0; i < corr_cols.size(); ++i) {
                string name = "qb_corr_" + to_string(i);
                fields.emplace_back(corr_cols[i].first + "." + corr_cols[i].second, name);
                corr_names.push_back(name);
            }
            string field_select;
            for (size_t i = 0; i < fields.size(); ++i) {
                if (i) field_select += ", ";
                field_select += fields[i].first + " AS " + fields[i].second;
            }
            string outer_rows_sql = "SELECT " + field_select + " FROM " +
                join_source(reverse_join_order) +
                (extra_where.empty() ? "" : " WHERE " + extra_where);
            string outer_scan_source = "(" + outer_rows_sql + ") AS qb_outer";

            string magic_sel, gb5_cols, eq_cond, adaptive_magic_sel, adaptive_group_cols;
            for (size_t i = 0; i < corr_cols.size(); ++i) {
                if (i) {
                    magic_sel += ", ";
                    gb5_cols += ", ";
                    eq_cond += " AND ";
                    adaptive_magic_sel += ", ";
                    adaptive_group_cols += ", ";
                }
                magic_sel += corr_names[i] + " AS m_" + corr_names[i];
                gb5_cols += "m_" + corr_names[i];
                eq_cond += "o." + corr_names[i] + " = g.m_" + corr_names[i];
                adaptive_magic_sel += corr_cols[i].first + "." + corr_cols[i].second +
                    " AS m_" + corr_names[i];
                adaptive_group_cols += "m.m_" + corr_names[i];
            }

            string rewritten_cond = corr_where;
            regex inner_alias_re("\\b" + inner_alias + R"(\.)", regex::icase);
            rewritten_cond = regex_replace(rewritten_cond, inner_alias_re, "s.");
            for (size_t i = 0; i < corr_cols.size(); ++i) {
                regex outer_ref_re("\\b" + corr_cols[i].first + "\\." + corr_cols[i].second + "\\b",
                                   regex::icase);
                rewritten_cond = regex_replace(rewritten_cond, outer_ref_re,
                                               "m.m_" + corr_names[i]);
                regex bare_col_re("(^|[^.\\w])" + corr_cols[i].second + "\\b", regex::icase);
                rewritten_cond = regex_replace(rewritten_cond, bare_col_re, "$1s." + corr_cols[i].second);
            }

            OperatorDAG dag;
            int s1 = dag.add_node({0, "scan_1", OpType::SCAN, {}, 0, outer_scan_source, "*"});
            int m2 = dag.add_node({0, "magic_2", OpType::MAGIC_SET, {s1}, 0, "", magic_sel});
            int s3 = dag.add_node({0, "scan_3", OpType::SCAN, {}, 0, inner_tbl, "*"});
            int j4 = dag.add_node({0, "join_cross_4", OpType::JOIN, {m2, s3}, 0, "",
                                   gb5_cols + ", s." + agg_col, rewritten_cond, "", "", "", "m", "s"});
            int g5 = dag.add_node({0, "groupby_5", OpType::GROUP_BY, {j4}, 0, "",
                                   gb5_cols + ", " + agg_fn + "(" + agg_col + ") AS agg_val",
                                   "", "", gb5_cols});
            int j6 = dag.add_node({0, "join_inner_6", OpType::JOIN, {s1, g5}, 0, "",
                                   "o.qb_group AS qb_group", eq_cond,
                                   "o.qb_cmp " + cmp_op + " g.agg_val", "", "", "o", "g"});
            int g7 = dag.add_node({0, "groupby_7", OpType::GROUP_BY, {j6}, 0, "",
                                   "qb_group AS " + group_col + ", COUNT(*) AS count",
                                   "", "", "qb_group"});
            if (!order_expr.empty()) {
                dag.add_node({0, "sort_8", OpType::SORT, {g7}, 0, "",
                              group_col + ", count", "", "", "", order_col});
            }

            dag.print_dag();
            string vanilla_sql = dag.emit_vanilla_cte(db.dialect());
            string folded_sql = dag.emit_folded_sql(db.dialect());
            auto r_orig = db.run_query(raw_sql, false);
            auto r_van = db.run_query(vanilla_sql, true);
            auto r_fold = db.run_query(folded_sql, true);

            string stage1_sql = "SELECT " + adaptive_group_cols + ", " + agg_fn + "(s." + agg_col +
                ") AS agg_val FROM (SELECT DISTINCT " + adaptive_magic_sel + " FROM " +
                join_source(reverse_join_order) +
                (extra_where.empty() ? "" : " WHERE " + extra_where) +
                ") m JOIN " + inner_tbl + " s ON " + rewritten_cond + " GROUP BY " +
                adaptive_group_cols + ";";
            auto adaptive_start = chrono::high_resolution_clock::now();
            db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
            if (!db.exec("CREATE TEMP TABLE _qb_stage_1 AS " + stage1_sql)) {
                db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
                return;
            }
            Telemetry telemetry = db.query_telemetry("_qb_stage_1");
            if (!telemetry.ok) {
                db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
                return;
            }
            long long checkpoint_rows = telemetry.rows;
            string min_v = telemetry.min_v, max_v = telemetry.max_v;
            cout << "\n--- Adaptive Checkpoint Telemetry ---\n";
            cout << "  Stage 1 rows = " << checkpoint_rows << " | min = " << min_v
                 << " | max = " << max_v << "\n";

            string adaptive_filter;
            if (checkpoint_rows > 0 && checkpoint_rows <= 100 &&
                (cmp_op == ">" || cmp_op == ">=")) {
                adaptive_filter = " AND o.qb_cmp " + cmp_op + " " + min_v;
            } else if (checkpoint_rows > 0 && checkpoint_rows <= 100 &&
                       (cmp_op == "<" || cmp_op == "<=")) {
                adaptive_filter = " AND o.qb_cmp " + cmp_op + " " + max_v;
            }
            string stage2_sql = "SELECT o.qb_group AS " + group_by_col +
                ", COUNT(*) AS count FROM (" + outer_rows_sql + ") o JOIN _qb_stage_1 g ON " +
                eq_cond + " WHERE o.qb_cmp " + cmp_op + " g.agg_val" + adaptive_filter +
                " GROUP BY o.qb_group" +
                (order_expr.empty() ? "" : " ORDER BY " + order_col) + ";";
            int adaptive_rows = 0;
            if (checkpoint_rows > 0) {
                cout << "  [Action] Mid-Query Re-Planning: ANALYZE _qb_stage_1\n";
                if (!adaptive_filter.empty()) {
                    cout << "  [Action] DYNAMIC FILTER INJECTED:" << adaptive_filter << "\n";
                }
                db.exec("ANALYZE _qb_stage_1;");
                adaptive_rows = db.run_query(stage2_sql, false).rows;
            }
            db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
            double adaptive_ms = chrono::duration<double, milli>(
                chrono::high_resolution_clock::now() - adaptive_start).count();

            if (checkpoint_rows == 0) {
                cout << "  [Action] SHORT-CIRCUIT: 0 rows -> Skipping Stage 2!\n";
            }
            cout << "\n--- Benchmark Results ---\n" << fixed << setprecision(2);
            cout << "1. Original SQL            : " << setw(9) << r_orig.ms << " ms (" << r_orig.rows << " rows)\n";
            cout << "2. Vanilla QueryBrew (CTE) : " << setw(9) << r_van.ms
                 << " ms (" << r_van.rows << " rows)  [" << speedup(r_orig.ms, r_van.ms) << "x]\n";
            cout << "3. Selective CTE Folding   : " << setw(9) << r_fold.ms
                 << " ms (" << r_fold.rows << " rows)  [" << speedup(r_orig.ms, r_fold.ms) << "x]\n";
            cout << "4. Adaptive Checkpoint     : " << setw(9) << adaptive_ms
                 << " ms (" << adaptive_rows << " rows)  [" << speedup(r_orig.ms, adaptive_ms) << "x]\n";
            return;
        }
    }

    // ---------------------------------------------------------
    // CASE A: Correlated Subquery in WHERE
    // Runs: Original vs Vanilla CTE vs Folded CTE vs Adaptive Checkpoint
    // ---------------------------------------------------------
    regex corr_re(
        R"(SELECT\s+(?:\w+\.)?(\w+)\s*,\s*COUNT\s*\(\s*\*\s*\)\s+FROM\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+WHERE\s+(?:([\s\S]+?)\s+AND\s+)?(?:\w+\.)?(\w+)\s*([<>]=?|=)\s*\(\s*SELECT\s+(\w+)\s*\(\s*(\w+)\s*\)\s+FROM\s+(\w+)\s+WHERE\s+([\s\S]+?)\s*\)\s+GROUP\s+BY\s+(?:\w+\.)?(\w+)(?:\s+ORDER\s+BY\s+(?:\w+\.)?(\w+))?)",
        regex::icase
    );
    if (regex_search(sql, m, corr_re)) {
        string grp_col = m[1], outer_tbl = m[2], alias = m[3].matched ? m[3].str() : m[2].str();
        string extra_where = m[4];
        string cmp_col = m[5], cmp_op = m[6];
        string agg_fn = m[7], agg_col = m[8], inner_tbl = m[9];
        string corr_where = m[10], order_col = m[12];

        // Clean outer alias prefix from extra_where if present
        string clean_extra = extra_where.empty() ? "" : regex_replace(extra_where, regex("\\b" + alias + "\\."), "");

        // Extract correlated columns
        vector<string> corr_cols;
        unordered_set<string> seen;
        regex alias_col_re("\\b" + alias + R"(\.(\w+))");
        for (sregex_iterator it(corr_where.begin(), corr_where.end(), alias_col_re), end; it != end; ++it) {
            if (seen.insert((*it)[1]).second) corr_cols.push_back((*it)[1]);
        }

        if (!corr_cols.empty()) {
        cout << "\n[Engine] Detected: Correlated Subquery -> Applying Magic Sets + Selective Folding + Adaptive Checkpoints\n";

        string outer_cols = cmp_col;
        for (const auto& c : corr_cols) outer_cols += ", " + c;
        if (!seen.count(grp_col)) outer_cols += ", " + grp_col;

        string magic_sel, gb5_cols, eq_cond;
        for (size_t i = 0; i < corr_cols.size(); ++i) {
            string c = corr_cols[i];
            magic_sel += c + " AS m_" + c + (i + 1 < corr_cols.size() ? ", " : "");
            gb5_cols  += "m_" + c + (i + 1 < corr_cols.size() ? ", " : "");
            eq_cond   += "s." + c + " = g.m_" + c + (i + 1 < corr_cols.size() ? " AND " : "");
        }

        string rewritten_cond = corr_where;
        for (const auto& c : corr_cols) {
            rewritten_cond = regex_replace(rewritten_cond, regex("\\b" + alias + "\\." + c + "\\b"), "m.m_" + c);
            rewritten_cond = regex_replace(rewritten_cond, regex("(^|[^.\\w])" + c + "\\b"), "$1s." + c);
        }

        // Build Operator DAG automatically
        OperatorDAG dag;
        int s1 = dag.add_node({0, "scan_1", OpType::SCAN, {}, 0, outer_tbl, outer_cols, "", clean_extra});
        int m2 = dag.add_node({0, "magic_2", OpType::MAGIC_SET, {s1}, 0, "", magic_sel});
        int s3 = dag.add_node({0, "scan_3", OpType::SCAN, {}, 0, inner_tbl, "*"});
        int j4 = dag.add_node({0, "join_cross_4", OpType::JOIN, {m2, s3}, 0, "", gb5_cols + ", s." + agg_col, rewritten_cond, "", "", "", "m", "s"});
        int g5 = dag.add_node({0, "groupby_5", OpType::GROUP_BY, {j4}, 0, "", gb5_cols + ", " + agg_fn + "(" + agg_col + ") AS agg_val", "", "", gb5_cols});
        int j6 = dag.add_node({0, "join_inner_6", OpType::JOIN, {s1, g5}, 0, "", "s." + grp_col, eq_cond, "s." + cmp_col + " " + cmp_op + " g.agg_val", "", "", "s", "g"});
        int g7 = dag.add_node({0, "groupby_7", OpType::GROUP_BY, {j6}, 0, "", grp_col + ", COUNT(*) AS count", "", "", grp_col});
        if (!order_col.empty()) dag.add_node({0, "sort_8", OpType::SORT, {g7}, 0, "", grp_col + ", count", "", "", "", order_col});

        dag.print_dag();

        string vanilla_sql = dag.emit_vanilla_cte(db.dialect());
        string folded_sql  = dag.emit_folded_sql(db.dialect());

        // Auto-generate Adaptive Checkpoint Stage 1 & Stage 2 directly from DAG metadata
        string s1_src = clean_extra.empty() ? outer_tbl : ("(SELECT " + outer_cols + " FROM " + outer_tbl + " WHERE " + clean_extra + ")");
        string stage1_sql = "SELECT " + gb5_cols + ", " + agg_fn + "(s." + agg_col + ") AS agg_val "
                            "FROM (SELECT DISTINCT " + magic_sel + " FROM " + s1_src + " o) m "
                            "JOIN " + inner_tbl + " s ON " + rewritten_cond + " GROUP BY " + gb5_cols + ";";

        // Run Benchmarks
        auto r_orig = db.run_query(raw_sql, false);
        auto r_van  = db.run_query(vanilla_sql, true);
        auto r_fold = db.run_query(folded_sql, true);

        // Run Adaptive Controller
        auto t1 = chrono::high_resolution_clock::now();
        db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
        if (!db.exec("CREATE TEMP TABLE _qb_stage_1 AS " + stage1_sql)) {
            db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
            return;
        }
        Telemetry telemetry = db.query_telemetry("_qb_stage_1");
        if (!telemetry.ok) {
            db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
            return;
        }
        long long actual_rows = telemetry.rows;
        string min_v = telemetry.min_v, max_v = telemetry.max_v;

        int adapt_rows = 0;
        cout << "\n--- Adaptive Checkpoint Telemetry ---\n";
        cout << "  Stage 1 rows = " << actual_rows << " | min = " << min_v << " | max = " << max_v << "\n";
        if (actual_rows == 0) {
            cout << "  [Action] SHORT-CIRCUIT: 0 rows -> Skipping Stage 2!\n";
        } else {
            string dyn_filter = "";
            if (actual_rows <= 100 && (cmp_op == ">" || cmp_op == ">=")) {
                dyn_filter = " AND s." + cmp_col + " " + cmp_op + " " + min_v;
                cout << "  [Action] DYNAMIC FILTER INJECTED:" << dyn_filter << "\n";
            } else if (actual_rows <= 100 && (cmp_op == "<" || cmp_op == "<=")) {
                dyn_filter = " AND s." + cmp_col + " " + cmp_op + " " + max_v;
                cout << "  [Action] DYNAMIC FILTER INJECTED:" << dyn_filter << "\n";
            }
            string stage2_sql = "SELECT s." + grp_col + ", COUNT(*) AS count FROM " + outer_tbl + " s "
                                "JOIN _qb_stage_1 g ON " + eq_cond + " WHERE " +
                                (clean_extra.empty() ? "" : (regex_replace(clean_extra, regex("(^|[^.\\w])(" + grp_col + ")\\b"), "$1s.$2") + " AND ")) +
                                "s." + cmp_col + " " + cmp_op + " g.agg_val" + dyn_filter +
                                " GROUP BY s." + grp_col + (order_col.empty() ? "" : " ORDER BY " + order_col) + ";";
            adapt_rows = db.run_query(stage2_sql, false).rows;
        }
        db.exec("DROP TABLE IF EXISTS _qb_stage_1;");
        double adapt_ms = chrono::duration<double, milli>(chrono::high_resolution_clock::now() - t1).count();

        cout << "\n--- Benchmark Results ---\n" << fixed << setprecision(2);
        cout << "1. Original SQL            : " << setw(9) << r_orig.ms << " ms (" << r_orig.rows << " rows)\n";
        cout << "2. Vanilla QueryBrew (CTE) : " << setw(9) << r_van.ms  << " ms (" << r_van.rows  << " rows)  [" << speedup(r_orig.ms, r_van.ms) << "x]\n";
        cout << "3. Selective CTE Folding   : " << setw(9) << r_fold.ms << " ms (" << r_fold.rows << " rows)  [" << speedup(r_orig.ms, r_fold.ms) << "x]\n";
        cout << "4. Adaptive Checkpoint     : " << setw(9) << adapt_ms  << " ms (" << adapt_rows  << " rows)  [" << speedup(r_orig.ms, adapt_ms) << "x]\n";
        return;
        }
    }

    // ---------------------------------------------------------
    // CASE B: COUNT(DISTINCT col) with GROUP BY
    // ---------------------------------------------------------
    regex distinct_re(
        R"(SELECT\s+(?:\w+\.)?(\w+)\s*,\s*COUNT\s*\(\s*DISTINCT\s+(?:\w+\.)?(\w+)\s*\)\s+FROM\s+(\w+)(?:\s+(?:AS\s+)?\w+)?\s+GROUP\s+BY\s+(?:\w+\.)?(\w+))",
        regex::icase
    );
    if (regex_search(sql, m, distinct_re) && same_identifier(m[1].str(), m[4].str())) {
        cout << "\n[Engine] Detected: COUNT(DISTINCT) -> Applying Two-Stage Distinct Split\n";
        string grp_col = m[1], dist_col = m[2], tbl = m[3];

        OperatorDAG dag;
        int s1 = dag.add_node({0, "scan_1", OpType::SCAN, {}, 0, tbl, grp_col + ", " + dist_col});
        int g2 = dag.add_node({0, "groupby_2", OpType::GROUP_BY, {s1}, 0, "", grp_col + ", " + dist_col, "", "", grp_col + ", " + dist_col});
        dag.add_node({0, "groupby_3", OpType::GROUP_BY, {g2}, 0, "", grp_col + ", COUNT(" + dist_col + ") AS count", "", "", grp_col});

        dag.print_dag();
        auto r_orig = db.run_query(raw_sql, false);
        auto r_van  = db.run_query(dag.emit_vanilla_cte(db.dialect()), true);
        auto r_fold = db.run_query(dag.emit_folded_sql(db.dialect()), true);

        cout << "\n--- Benchmark Results ---\n" << fixed << setprecision(2);
        cout << "1. Original SQL            : " << setw(9) << r_orig.ms << " ms (" << r_orig.rows << " rows)\n";
        cout << "2. Vanilla QueryBrew (CTE) : " << setw(9) << r_van.ms  << " ms (" << r_van.rows  << " rows)  [" << speedup(r_orig.ms, r_van.ms) << "x]\n";
        cout << "3. Selective CTE Folding   : " << setw(9) << r_fold.ms << " ms (" << r_fold.rows << " rows)  [" << speedup(r_orig.ms, r_fold.ms) << "x]\n";
        return;
    }

    // ---------------------------------------------------------
    // CASE C: 3-Table Star Join -> Target-Aware Cost Calibration
    // ---------------------------------------------------------
    regex join3_re(
        R"(SELECT\s+([\s\S]+?)\s+FROM\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+JOIN\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+ON\s+([\s\S]+?)\s+JOIN\s+(\w+)(?:\s+(?:AS\s+)?(\w+))?\s+ON\s+([\s\S]+?)(?:\s+(WHERE\s+[\s\S]*?))?(?:\s+(GROUP\s+BY\s+[\s\S]*?))?(?:\s+(ORDER\s+BY\s+[\s\S]*?))?(?:\s*;\s*)?$)",
        regex::icase
    );
    if (regex_search(sql, m, join3_re)) {
        cout << "\n[Engine] Detected: Multi-Table Join -> Applying Target-Aware Cost Calibration\n";
        string proj = m[1], t1 = m[2], a1 = m[3].matched ? m[3].str() : m[2].str();
        string t2 = m[4], a2 = m[5].matched ? m[5].str() : m[4].str(), on2 = m[6];
        string t3 = m[7], a3 = m[8].matched ? m[8].str() : m[7].str(), on3 = m[9];

        // Extract join column for t2 and t3
        smatch cm2, cm3;
        regex col_re2("\\b" + a2 + R"(\.(\w+))"), col_re3("\\b" + a3 + R"(\.(\w+))");
        string c2 = regex_search(on2, cm2, col_re2) ? cm2[1].str() : "";
        string c3 = regex_search(on3, cm3, col_re3) ? cm3[1].str() : "";

        long long n1 = db.get_table_rows(t1);
        long long n2 = db.get_table_rows(t2);
        long long n3 = db.get_table_rows(t3);
        if (n1 < 0 || n2 < 0 || n3 < 0) return;
        bool idx2 = !c2.empty() && db.has_btree_index(t2, c2);
        bool idx3 = !c3.empty() && db.has_btree_index(t3, c3);

        cout << "  [Catalog] " << t1 << ": " << n1 << " rows\n";
        cout << "  [Catalog] " << t2 << ": " << n2 << " rows | Index(" << c2 << "): " << (idx2 ? "YES" : "NO") << "\n";
        cout << "  [Catalog] " << t3 << ": " << n3 << " rows | Index(" << c3 << "): " << (idx3 ? "YES" : "NO") << "\n";

        double unaware_2 = (double)(n1 + n2), unaware_3 = (double)(n1 + n3);
        double aware_2 = idx2 ? n1 * log2(max(2LL, n2)) * 1.5 : (double)(n1 + n2);
        double aware_3 = idx3 ? n1 * log2(max(2LL, n3)) * 1.5 : (double)(n1 + n3);

        string alias1 = a1 == t1 ? "" : " " + a1;
        string alias2 = a2 == t2 ? "" : " " + a2;
        string alias3 = a3 == t3 ? "" : " " + a3;
        string order_23 = "SELECT " + proj + " FROM " + t1 + alias1 + " JOIN " + t2 + alias2 + " ON " + on2 + " JOIN " + t3 + alias3 + " ON " + on3 + ";";
        string order_32 = "SELECT " + proj + " FROM " + t1 + alias1 + " JOIN " + t3 + alias3 + " ON " + on3 + " JOIN " + t2 + alias2 + " ON " + on2 + ";";

        string trailing_clause;
        for (size_t i = 10; i <= 12; ++i) {
            if (m[i].matched) trailing_clause += " " + m[i].str();
        }
        order_23.insert(order_23.size() - 1, trailing_clause);
        order_32.insert(order_32.size() - 1, trailing_clause);
        string unaware_sql = (unaware_2 <= unaware_3) ? order_23 : order_32;
        string aware_sql = (aware_2 <= aware_3) ? order_23 : order_32;

        auto r_unaware = db.run_query(unaware_sql, true);
        auto r_aware   = db.run_query(aware_sql, true);

        cout << "\n--- Benchmark Results ---\n" << fixed << setprecision(2);
        cout << "1. Unaware Join Order      : " << setw(9) << r_unaware.ms << " ms\n";
        cout << "2. Target-Aware Join Order : " << setw(9) << r_aware.ms   << " ms  [" << speedup(r_unaware.ms, r_aware.ms) << "x]\n";
        return;
    }

    cout << "\n[Engine] Pattern not matched. Running directly on " << db.name() << "...\n";
    auto r = db.run_query(raw_sql, false);
    cout << "Execution Time: " << fixed << setprecision(2) << r.ms << " ms (" << r.rows << " rows)\n";
}

int main(int argc, char** argv) {
    string engine = "postgres";
    string sqlite_path = "querybrew.db";
    for (int i = 1; i < argc; ++i) {
        string arg = argv[i];
        if (arg != "--engine" || i + 1 >= argc) {
            cerr << "Usage: " << argv[0] << " [--engine postgres|sqlite [path.db]]\n";
            return 2;
        }
        engine = argv[++i];
        if (engine == "sqlite") {
            if (i + 1 < argc && string(argv[i + 1]).rfind("--", 0) != 0) {
                sqlite_path = argv[++i];
            }
        } else if (engine != "postgres") {
            cerr << "Unsupported engine: " << engine << "\n";
            return 2;
        }
    }

    unique_ptr<DBBackend> db;
    if (engine == "postgres") {
        auto postgres = make_unique<PostgresBackend>(
            "host=localhost dbname=querybrew user=postgres password=postgres");
        if (!postgres->connected()) {
            cerr << "Connection failed: " << postgres->error_message() << "\n";
            return 1;
        }
        postgres->exec("SET client_min_messages = warning;");
        db = move(postgres);
    } else {
        auto sqlite = make_unique<SQLiteBackend>(sqlite_path);
        if (!sqlite->connected()) {
            cerr << "Connection failed: " << sqlite->error_message() << "\n";
            return 1;
        }
        db = move(sqlite);
    }

    cout << "======================================================\n";
    cout << "  QueryBrew Unified Optimizer CLI (" << db->name() << ")\n";
    cout << "  Enter any SQL query ending with ';' (or 'exit;')\n";
    cout << "======================================================\n";

    while (true) {
        cout << "\nquerybrew> ";
        string line, full_sql;
        while (getline(cin, line)) {
            full_sql += line + " ";
            if (line.find(';') != string::npos) break;
        }
        if (!cin || normalize_sql(full_sql) == "exit") break;
        if (normalize_sql(full_sql).empty()) continue;

        process_sql(*db, full_sql);
    }
    return 0;
}