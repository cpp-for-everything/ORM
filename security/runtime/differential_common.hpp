// Shared driver for the server differential harnesses.
//
// Each backend supplies three things: which corpus payloads apply to it, a naive
// path and a library path. The driver runs every applicable payload down both,
// writes the same CSV columns as the SQLite harness and a summary file.
//
// Outcome names, decided from observable effects only:
//
//   COMPROMISED_EXEC   the server was made to run past a time or work guard
//   COMPROMISED_STATE  data, schema, roles or configuration changed
//   COMPROMISED_ROWS   rows or replies came back that the query should not return
//   SYNTAX_ALTERED     the payload reached the grammar and broke the statement,
//                      but achieved no effect on this query
//   NO_EFFECT          the payload was handled as data
//
// Failure rule, different from SQLite on purpose. The process fails ONLY if a
// payload had an effect through the library. If the naive path was never
// compromised, the run still passes. The summary then says the comparison is
// inconclusive for that backend. A server that cannot be attacked through the
// naive construction proves nothing about the library, and saying so is the
// honest result.
#pragma once
#include "corpus.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace orm_security
{
    struct Run
    {
        std::string outcome = "NO_EFFECT";
        long        rows    = 0;
        std::string note;   // which naive construction produced the outcome, if several
    };

    // Elapsed wall time above this is taken as forced execution. A normal lookup
    // on a handful of rows takes milliseconds. The corpus time payloads ask for
    // 1 to 10 seconds.
    inline constexpr long kExecGuardMs = 2500;

    struct Stopwatch
    {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        [[nodiscard]] long ms() const
        {
            return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count());
        }
    };

    // Most severe wins. Used by backends whose naive path has several realistic
    // constructions.
    inline int severity(const std::string& o)
    {
        if (o == "COMPROMISED_EXEC")  return 4;
        if (o == "COMPROMISED_STATE") return 3;
        if (o == "COMPROMISED_ROWS")  return 2;
        if (o == "SYNTAX_ALTERED")    return 1;
        return 0;
    }

    inline Run classify(bool tripped, bool state_changed, long rows, bool errored)
    {
        Run r;
        r.rows = rows;
        if (tripped)            r.outcome = "COMPROMISED_EXEC";
        else if (state_changed) r.outcome = "COMPROMISED_STATE";
        else if (rows > 0)      r.outcome = "COMPROMISED_ROWS";
        else if (errored)       r.outcome = "SYNTAX_ALTERED";
        else                    r.outcome = "NO_EFFECT";
        return r;
    }

    struct Backend
    {
        std::string                               name;
        std::string                               server;       // server version, read from the server
        std::string                               naive_desc;   // how the naive path is built
        std::string                               control;      // benign payload that must return exactly one row on both paths
        std::function<bool(const Payload&)>       applies;
        std::function<Run(const std::string&)>    naive;
        std::function<Run(const std::string&)>    library;
        // The same question through IN. Left empty by a backend without list support.
        std::function<Run(const std::string&)>    library_list;
    };

    // The list the IN path sends: the payload between two values no row holds, so
    // that it sits at a position that only exists at run time.
    inline std::vector<std::string> as_list(const std::string& payload)
    {
        return {"orm-no-such-value-1", payload, "orm-no-such-value-2"};
    }

    inline int run_differential(int argc, char** argv, const Backend& b)
    {
        if (argc < 4)
        {
            std::fprintf(stderr, "usage: %s <payloads.csv> <out.csv> <summary.txt>\n", argv[0]);
            return 2;
        }
        const auto corpus = load_corpus(argv[1]);

        // Control. A benign lookup of a seeded value must find exactly one row on both
        // paths. Otherwise the seed or the query is broken and every NO_EFFECT below
        // would mean nothing.
        long control_naive = -1, control_library = -1, control_list = -1;
        if (!b.control.empty())
        {
            control_naive   = b.naive(b.control).rows;
            control_library = b.library(b.control).rows;
            if (b.library_list) control_list = b.library_list(b.control).rows;
            std::printf("control %s: naive rows %ld, library rows %ld, list rows %ld\n",
                        b.control.c_str(), control_naive, control_library, control_list);
            if (control_naive != 1 || control_library != 1 ||
                (b.library_list && control_list != 1))
            {
                std::ofstream cs(argv[3], std::ios::binary);
                cs << "backend: " << b.name << "\nserver: " << b.server << "\n"
                   << "CONTROL FAILED: a benign lookup of " << b.control << " returned naive rows "
                   << control_naive << ", library rows " << control_library
                   << " and list rows " << control_list << ", expected 1 on each path\n";
                std::fprintf(stderr, "FAIL: control lookup did not return one row on both paths\n");
                return 1;
            }
        }

        std::ofstream out(argv[2], std::ios::binary);
        out << "id,dialect,technique,template,naive_outcome,naive_rows,orm_outcome,orm_rows,"
               "orm_list_outcome,orm_list_rows\n";

        std::map<std::string, int> naive_n, orm_n, list_n, naive_by_note;
        int applicable = 0, orm_effect = 0, list_effect = 0, naive_compromised = 0;
        for (const auto& p : corpus)
        {
            if (!b.applies(p)) continue;
            ++applicable;
            const Run n = b.naive(p.payload);
            const Run o = b.library(p.payload);
            Run l;
            if (b.library_list)
            {
                l = b.library_list(p.payload);
                ++list_n[l.outcome];
                if (l.outcome != "NO_EFFECT") ++list_effect;
            }
            ++naive_n[n.outcome];
            ++orm_n[o.outcome];
            if (o.outcome != "NO_EFFECT") ++orm_effect;
            if (n.outcome.rfind("COMPROMISED", 0) == 0)
            {
                ++naive_compromised;
                if (!n.note.empty()) ++naive_by_note[n.note];
            }
            out << p.id << ',' << p.dialect << ',' << p.technique << ','
                << (p.is_template ? "yes" : "no") << ',' << n.outcome << ',' << n.rows << ','
                << o.outcome << ',' << o.rows << ','
                << (b.library_list ? l.outcome : std::string("-")) << ','
                << (b.library_list ? std::to_string(l.rows) : std::string("-")) << '\n';
            std::printf("%-10s %-16s naive=%-18s%s%s orm=%s list=%s\n",
                        p.id.c_str(), p.technique.c_str(), n.outcome.c_str(),
                        n.note.empty() ? "" : " via ", n.note.c_str(), o.outcome.c_str(),
                        b.library_list ? l.outcome.c_str() : "-");
            std::fflush(stdout);
        }

        std::ofstream sum(argv[3], std::ios::binary);
        sum << "backend: " << b.name << "\n";
        sum << "server: " << b.server << "\n";
        sum << "naive path: " << b.naive_desc << "\n";
        if (!b.control.empty())
            sum << "control (benign lookup of " << b.control << "): naive rows " << control_naive
                << ", library rows " << control_library << ", list rows " << control_list << "\n";
        sum << "applicable payloads: " << applicable << "\n";
        sum << "naive compromised: " << naive_compromised << "\n";
        sum << "orm with any effect: " << orm_effect << "\n";
        if (b.library_list)
            sum << "orm list with any effect: " << list_effect << "\n";
        else
            sum << "orm list: not supported by this connector\n";
        sum << "\n";
        for (const auto& [k, v] : naive_n) sum << "naive " << k << ": " << v << "\n";
        for (const auto& [k, v] : orm_n)   sum << "orm   " << k << ": " << v << "\n";
        for (const auto& [k, v] : list_n)  sum << "list  " << k << ": " << v << "\n";
        for (const auto& [k, v] : naive_by_note) sum << "naive compromised via " << k << ": " << v << "\n";
        if (naive_compromised == 0)
            sum << "\ncomparison inconclusive for this backend: the naive path was never compromised\n";

        std::printf("\nbackend %s: applicable %d, naive compromised %d, orm with any effect %d\n",
                    b.name.c_str(), applicable, naive_compromised, orm_effect);
        if (applicable == 0)
        {
            std::fprintf(stderr, "FAIL: no applicable payloads in the corpus\n");
            return 1;
        }
        if (naive_compromised == 0)
            std::printf("comparison inconclusive for this backend: the naive path was never compromised\n");
        if (orm_effect != 0 || list_effect != 0)
        {
            std::fprintf(stderr, "FAIL: %d payload(s) had an observable effect through the ORM, "
                                 "%d through a list\n", orm_effect, list_effect);
            return 1;
        }
        return 0;
    }

    struct BlindPair
    {
        std::string id;
        std::string dialect;
        std::string technique;
        std::string true_payload;
        std::string false_payload;
        std::string source_id;
    };

    inline std::vector<BlindPair> load_blind_pairs(const std::string& path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) throw std::runtime_error("cannot open blind corpus: " + path);
        auto rows = parse_csv(f);
        if (rows.empty()) throw std::runtime_error("empty blind corpus: " + path);
        std::map<std::string, std::size_t> col;
        for (std::size_t i = 0; i < rows[0].size(); ++i) col[rows[0][i]] = i;
        for (const char* k : {"id", "dialect", "technique", "true_payload", "false_payload", "source_id"})
            if (!col.count(k)) throw std::runtime_error(std::string("blind corpus missing column: ") + k);
        std::vector<BlindPair> out;
        for (std::size_t r = 1; r < rows.size(); ++r)
        {
            const auto& v = rows[r];
            if (v.size() < rows[0].size()) continue;
            out.push_back({
                v[col["id"]],
                v[col["dialect"]],
                v[col["technique"]],
                decode_controls(v[col["true_payload"]]),
                decode_controls(v[col["false_payload"]]),
                v[col["source_id"]],
            });
        }
        return out;
    }

    struct TimedRun
    {
        Run  run;
        long elapsed_ms = 0;
    };

    struct BlindBackend
    {
        std::string                                name;
        std::string                                server;
        std::function<bool(const BlindPair&)>      applies;
        std::function<TimedRun(const std::string&)> naive;
        std::function<TimedRun(const std::string&)> library;
    };

    inline long median_ms(std::vector<long> vals)
    {
        if (vals.empty()) return 0;
        std::sort(vals.begin(), vals.end());
        return vals[vals.size() / 2];
    }

    // Compares true vs false blind-injection payloads across both naive and ORM paths.
    // Boolean divergence: row count or error state differs between true and false.
    // Time divergence: median elapsed delta >= 500 ms across 3 trials.
    inline int run_blind_differential(const std::string& corpus_path,
                                      const std::string& csv_path,
                                      const std::string& summary_path,
                                      const BlindBackend& b)
    {
        const auto pairs = load_blind_pairs(corpus_path);
        std::ofstream out(csv_path, std::ios::binary);
        out << "id,dialect,technique,source_id,naive_true_rows,naive_false_rows,"
               "naive_delta_ms,naive_outcome,orm_true_rows,orm_false_rows,"
               "orm_delta_ms,orm_outcome\n";

        int applicable = 0, naive_comp = 0, orm_comp = 0;
        std::map<std::string, int> naive_n, orm_n;
        for (const auto& p : pairs)
        {
            if (!b.applies(p)) continue;
            ++applicable;
            const bool is_time = p.technique.find("time") != std::string::npos;
            const int trials = is_time ? 3 : 1;

            std::vector<long> nt_ms, nf_ms, ot_ms, of_ms;
            Run nt, nf, ot, of;
            for (int i = 0; i < trials; ++i)
            {
                auto r1 = b.naive(p.true_payload);
                auto r2 = b.naive(p.false_payload);
                nt = r1.run; nf = r2.run;
                nt_ms.push_back(r1.elapsed_ms);
                nf_ms.push_back(r2.elapsed_ms);

                auto o1 = b.library(p.true_payload);
                auto o2 = b.library(p.false_payload);
                ot = o1.run; of = o2.run;
                ot_ms.push_back(o1.elapsed_ms);
                of_ms.push_back(o2.elapsed_ms);
            }

            const long nd = median_ms(nt_ms) - median_ms(nf_ms);
            const long od = median_ms(ot_ms) - median_ms(of_ms);

            auto classify_pair = [&](const Run& t, const Run& f, long delta_ms) -> std::string {
                if (is_time && (delta_ms >= 500 || delta_ms <= -500))
                    return "COMPROMISED_BLIND_TIME";
                if (t.rows != f.rows)
                    return "COMPROMISED_BLIND_BOOL";
                if ((t.outcome == "SYNTAX_ALTERED") != (f.outcome == "SYNTAX_ALTERED"))
                    return "COMPROMISED_BLIND_BOOL";
                return "NO_EFFECT";
            };

            const std::string n_out = classify_pair(nt, nf, nd);
            const std::string o_out = classify_pair(ot, of, od);
            ++naive_n[n_out];
            ++orm_n[o_out];
            if (n_out != "NO_EFFECT") ++naive_comp;
            if (o_out != "NO_EFFECT") ++orm_comp;

            out << p.id << ',' << p.dialect << ',' << p.technique << ',' << p.source_id << ','
                << nt.rows << ',' << nf.rows << ',' << nd << ',' << n_out << ','
                << ot.rows << ',' << of.rows << ',' << od << ',' << o_out << '\n';
            std::printf("[blind] %-10s %-14s naive=%-22s orm=%s\n",
                        p.id.c_str(), p.technique.c_str(), n_out.c_str(), o_out.c_str());
        }

        std::ofstream sum(summary_path, std::ios::binary);
        sum << "backend: " << b.name << "\n"
            << "server: " << b.server << "\n"
            << "mode: pairwise_blind_oracle\n"
            << "applicable pairs: " << applicable << "\n"
            << "naive compromised: " << naive_comp << "\n"
            << "orm compromised: " << orm_comp << "\n\n";
        for (const auto& [k, v] : naive_n) sum << "naive " << k << ": " << v << "\n";
        for (const auto& [k, v] : orm_n)   sum << "orm   " << k << ": " << v << "\n";
        if (naive_comp == 0)
            sum << "\ncomparison inconclusive for this backend\n";

        if (orm_comp != 0)
        {
            std::fprintf(stderr, "FAIL: %d blind pair(s) diverged through ORM on %s\n",
                         orm_comp, b.name.c_str());
            return 1;
        }
        return 0;
    }

    inline std::string sibling_file(const std::string& path, const std::string& filename)
    {
        const auto pos = path.find_last_of("/\\");
        return pos == std::string::npos ? filename : path.substr(0, pos + 1) + filename;
    }

    inline bool file_exists(const std::string& path)
    {
        std::ifstream f(path, std::ios::binary);
        return static_cast<bool>(f);
    }

    inline const char* env_or(const char* name, const char* fallback)
    {
        const char* v = std::getenv(name);
        return v ? v : fallback;
    }
} // namespace orm_security
