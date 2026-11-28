# QueryBrew: Target-Aware SQL-to-SQL Query Optimizer

A C++ SQL-to-SQL query optimizer that rewrites complex analytical queries—correlated subqueries, disjunctive predicates, `COUNT(DISTINCT)` aggregations, and multi-way joins—into optimized SQL without modifying database engine internals.

Built on a pluggable `DBBackend` interface supporting **PostgreSQL** (`libpq`) and **SQLite** (`sqlite3`).

## Core Optimizations

1. **Magic Sets Decorrelation & Operator DAG**
   Translates correlated subqueries into an explicit Operator DAG using deduplicated correlation keys (Magic Sets) and hash/inner joins, eliminating per-row nested subquery execution.
2. **Target-Aware Cost Calibration**
   Probes live `EXPLAIN (FORMAT JSON)` costs on PostgreSQL (with automatic fallback to catalog row counts + B-tree index discovery on SQLite) to choose optimal join orders.
3. **Selective CTE Folding**
   Inspects DAG node out-degrees to keep shared nodes (`out_degree > 1`) and Magic Sets materialized while collapsing linear pipelines into flat SQL, removing optimization fences and enabling index pushdown.
4. **Mid-Query Adaptive SQL Checkpoints**
   Splits decorrelated execution into two stages via a RAM-resident temp table (`_qb_stage_1`), probes exact runtime telemetry (`COUNT`, `MIN`, `MAX`), and applies:
   - **Short-Circuiting** when Stage 1 produces 0 rows
   - **Mid-Query Re-Planning** via `ANALYZE _qb_stage_1`
   - **Dynamic Range-Filter Injection** using observed `MIN`/`MAX` bounds to prune outer scans

## Project Structure

| File | Description |
| :--- | :--- |
| `querybrew_unified.cpp` | Operator DAG builder, SQL pattern dispatcher, rewriter, adaptive controller, and interactive CLI |
| `db_backend.h` | Engine-agnostic `DBBackend` abstract interface and SQL `Dialect` configuration |
| `pg_backend.h` | PostgreSQL adapter (`libpq`, `pg_indexes`, `EXPLAIN (FORMAT JSON)`, `join_collapse_limit`) |
| `sqlite_backend.h` | SQLite adapter (`sqlite3`, `PRAGMA index_list`/`index_info`, `CROSS JOIN` join-order locking) |

## Build & Run (Linux / WSL Ubuntu)

### Prerequisites
```bash
sudo apt update && sudo apt install -y g++ libpq-dev libsqlite3-dev
```

### Compile
```bash
g++ -O2 -I/usr/include/postgresql querybrew_unified.cpp -o querybrew_unified -lpq -lsqlite3
```

### Run
```bash
# PostgreSQL (default: localhost, db=querybrew, user=postgres)
./querybrew_unified --engine postgres

# SQLite (local .db file)
./querybrew_unified --engine sqlite querybrew.db
```

Enter any SQL query terminated with `;` at the `querybrew>` prompt (or `exit;` to quit).

## Live Benchmark Results (PostgreSQL)

### 1. Three-Table Join + Correlated Subquery (All Extensions Combined)
| Configuration | Execution Time | Speedup |
| :--- | :---: | :---: |
| Original SQL (Native PostgreSQL) | 35,807.02 ms | 1.00× |
| Vanilla QueryBrew (Materialized CTEs) | 475.20 ms | 75.35× |
| + Selective CTE Folding | 434.61 ms | 82.39× |
| + Adaptive Checkpoint (`ANALYZE` + Dynamic Filter) | **130.44 ms** | **274.50×** |

### 2. Disjunctive (`OR`) Correlated Subquery
| Configuration | Execution Time | Speedup |
| :--- | :---: | :---: |
| Original SQL (Native PostgreSQL) | 18,600.32 ms | 1.00× |
| Vanilla QueryBrew (Materialized CTEs) | 860.20 ms | 21.62× |
| + Selective CTE Folding | 499.76 ms | 37.22× |
| + Adaptive Checkpoint | **298.98 ms** | **62.21×** |

## Reference
Inspired by *QueryBrew: System-Agnostic SQL-to-SQL Query Optimization* (Schmidt et al., TUM, 2024).