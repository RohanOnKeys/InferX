// Stage 3, step 2 (C2): does one llama-hpx engine give the same tokens every
// time it runs the same sessions?
//
// Each run starts a fresh engine and plays every session of the fixture file
// on it, turn by turn; a turn's prompt extends the session, so the engine
// reuses the session's resident KV cache. Greedy sampling.
//
//   alone     one session at a time; the first such run is the reference
//   together  all sessions at once, with start offsets that change from run to
//             run, so a session's neighbours in the batch change too
//
// C2 passes when every alone run equals the reference. For together, every
// session that differs is printed with its first differing token and the logit
// gap there between the reference token and the token produced.
//
// Threads: HPX runs one worker, which HPX pins to one core. The engine task
// computes on that worker; llama.cpp's other compute threads get one core each
// on the same NUMA node through an explicit thread pool, because by default
// they inherit the worker's core.

#include "common.h"
#include "engine.h"
#include "ggml-backend.h"
#include "ggml-cpu.h"
#include "llama.h"

#include <hpx/hpx.hpp>
#include <hpx/hpx_finalize.hpp>
#include <hpx/hpx_start.hpp>
#include <hpx/init.hpp>

#include <sched.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using tokens = std::vector<llama_token>;

struct options
{
    std::string model;
    std::string sessions;
    int runs = 2;
    int threads = 8;
    int max_new = 64;
};

struct session
{
    std::string name;
    std::vector<tokens> turns;    // tokens each turn adds to the session
};

struct session_output
{
    std::vector<tokens> prompts;      // full prompt of each turn
    std::vector<tokens> generated;    // tokens produced in each turn
};

struct run_output
{
    std::vector<session_output> sessions;
    bool ok = false;
};

[[noreturn]] void fail(std::string const& what)
{
    std::printf("ERROR %s\n", what.c_str());
    std::fflush(stdout);
    // An engine may still be decoding: leave without freeing its context.
    std::_Exit(1);
}

options parse(int argc, char** argv)
{
    options o;
    for (int i = 1; i < argc; i += 2)
    {
        std::string const a = argv[i];
        if (i + 1 >= argc)
            fail("missing value for " + a);
        std::string const v = argv[i + 1];
        if (a == "--model")
            o.model = v;
        else if (a == "--sessions")
            o.sessions = v;
        else if (a == "--runs")
            o.runs = std::atoi(v.c_str());
        else if (a == "--threads")
            o.threads = std::atoi(v.c_str());
        else if (a == "--max-new")
            o.max_new = std::atoi(v.c_str());
        else
            fail("unknown option " + a);
    }
    if (o.model.empty() || o.sessions.empty() || o.runs < 2 || o.threads < 1 ||
        o.max_new < 1)
    {
        fail("usage: --model <gguf> --sessions <file> [--runs N>=2] "
            "[--threads N] [--max-new N]");
    }
    return o;
}

std::vector<session> load_sessions(
    std::string const& path, llama_vocab const* vocab)
{
    std::ifstream in(path);
    if (!in)
        fail("cannot read " + path);
    std::vector<session> all;
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#')
            continue;
        auto const sp = line.find(' ');
        if (sp == std::string::npos)
            fail("bad line in " + path + ": " + line);
        std::string const name = line.substr(0, sp);
        auto it = std::find_if(all.begin(), all.end(),
            [&](session const& s) { return s.name == name; });
        if (it == all.end())
            it = all.insert(all.end(), session{name, {}});
        bool const first = it->turns.empty();
        std::string const text = std::string(first ? "" : "\n") +
            "User: " + line.substr(sp + 1) + "\nAssistant:";
        it->turns.push_back(common_tokenize(vocab, text, first, false));
    }
    if (all.empty())
        fail("no sessions in " + path);
    for (auto const& s : all)
    {
        if (s.turns.size() != all.front().turns.size())
            fail("session " + s.name + " has a different number of turns");
    }
    return all;
}

///////////////////////////////////////////////////////////////////////////////
// Cores

std::set<int> parse_cpulist(std::string const& text)
{
    std::set<int> cpus;
    std::stringstream ss(text);
    std::string part;
    while (std::getline(ss, part, ','))
    {
        if (part.empty() || part[0] < '0' || part[0] > '9')
            continue;
        auto const dash = part.find('-');
        int const lo = std::atoi(part.c_str());
        int const hi = dash == std::string::npos ?
            lo :
            std::atoi(part.c_str() + dash + 1);
        for (int c = lo; c <= hi; ++c)
            cpus.insert(c);
    }
    return cpus;
}

std::set<int> read_cpulist(std::string const& path)
{
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return parse_cpulist(line);
}

// n cores on the NUMA node of worker_cpu, one hardware thread per core,
// without the worker's own core.
std::vector<int> choose_cores(int worker_cpu, int n)
{
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
        fail("sched_getaffinity failed");

    std::set<int> node;
    for (int i = 0;; ++i)
    {
        std::set<int> const cpus = read_cpulist(
            "/sys/devices/system/node/node" + std::to_string(i) + "/cpulist");
        if (cpus.empty())
            break;
        if (cpus.count(worker_cpu))
            node = cpus;
    }
    if (node.empty())
        fail("no NUMA node found for cpu " + std::to_string(worker_cpu));

    std::vector<int> chosen;
    for (int c : node)
    {
        std::set<int> const siblings =
            read_cpulist("/sys/devices/system/cpu/cpu" + std::to_string(c) +
                "/topology/thread_siblings_list");
        if (siblings.count(worker_cpu) || c == worker_cpu ||
            !CPU_ISSET(c, &allowed) ||
            (!siblings.empty() && *siblings.begin() != c))
        {
            continue;
        }
        chosen.push_back(c);
        if (static_cast<int>(chosen.size()) == n)
            return chosen;
    }
    fail("not enough free cores for " + std::to_string(n) + " threads");
}

// Functions of llama.cpp's CPU backend, looked up the way llama.cpp's own
// tools do it.
template <typename F>
F* cpu_backend_function(char const* name)
{
    ggml_backend_dev_t const dev =
        ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_CPU);
    if (dev == nullptr)
        fail("no CPU backend");
    void* const f = ggml_backend_reg_get_proc_address(
        ggml_backend_dev_backend_reg(dev), name);
    if (f == nullptr)
        fail(std::string(name) + " not found");
    return reinterpret_cast<F*>(f);
}

ggml_threadpool* make_pool(std::vector<int> const& cpus)
{
    auto* const pool_new =
        cpu_backend_function<decltype(ggml_threadpool_new)>(
            "ggml_threadpool_new");
    ggml_threadpool_params p =
        ggml_threadpool_params_default(static_cast<int>(cpus.size()));
    for (int c : cpus)
        p.cpumask[c] = true;
    p.strict_cpu = true;    // one core per thread
    return pool_new(&p);
}

///////////////////////////////////////////////////////////////////////////////

llama_context* make_context(
    llama_model* model, ggml_threadpool* pool, int threads, int n_seq)
{
    llama_context_params p = llama_context_default_params();
    p.n_ctx = 2048u * static_cast<uint32_t>(n_seq);    // 2048 per session
    p.n_batch = 2048;
    p.n_seq_max = static_cast<uint32_t>(n_seq);
    p.n_threads = threads;
    p.n_threads_batch = threads;
    llama_context* ctx = llama_init_from_model(model, p);
    if (ctx == nullptr)
        fail("context creation failed");
    llama_attach_threadpool(ctx, pool, pool);
    return ctx;
}

// Play one session on the engine; runs as an HPX task.
session_output play(
    engine& eng, session const& s, int index, int max_new, int delay_ms)
{
    if (delay_ms > 0)
        hpx::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));

    session_output out;
    tokens history;
    for (std::size_t t = 0; t != s.turns.size(); ++t)
    {
        history.insert(history.end(), s.turns[t].begin(), s.turns[t].end());

        submit_request req;
        req.request_id = index * 100 + static_cast<int>(t) + 1;
        req.prompt_tokens = history;
        req.decode_budget = max_new;
        req.session_id = s.name;
        request_result r = eng.submit_request(std::move(req)).result.get();
        if (r.status != request_status::completed)
            throw std::runtime_error(s.name + ": request did not complete");

        out.prompts.push_back(history);
        history.insert(history.end(), r.generated_tokens.begin(),
            r.generated_tokens.end());
        out.generated.push_back(std::move(r.generated_tokens));
    }
    return out;
}

run_output run_once(llama_model* model, ggml_threadpool* pool, options const& o,
    std::vector<session> const& all, bool together, int run)
{
    int const n = static_cast<int>(all.size());
    llama_vocab const* vocab = llama_model_get_vocab(model);
    llama_context* ctx = make_context(model, pool, o.threads, n);

    run_output out;
    out.sessions.resize(all.size());
    {
        engine_options opts;
        opts.lib.ctx = ctx;
        opts.lib.vocab = vocab;
        opts.lib.n_vocab = llama_vocab_n_tokens(vocab);
        opts.lib.batch_capacity = 2048;
        opts.lib.n_seq_max = n;
        opts.lib.initial_idle_slots = n;
        opts.lib.keep_alive = true;

        auto const t0 = std::chrono::steady_clock::now();
        engine eng(std::move(opts));
        hpx::future<void> engine_done = hpx::async([&] { eng.run(); });

        if (together)
        {
            std::vector<hpx::future<session_output>> f;
            for (int s = 0; s != n; ++s)
            {
                int const delay_ms = (s * (run + 1)) % 5 * 40;
                f.push_back(hpx::async([&, s, delay_ms] {
                    return play(eng, all[s], s, o.max_new, delay_ms);
                }));
            }
            for (int s = 0; s != n; ++s)
                out.sessions[s] = f[s].get();
        }
        else
        {
            for (int s = 0; s != n; ++s)
            {
                out.sessions[s] = hpx::async([&, s] {
                    return play(eng, all[s], s, o.max_new, 0);
                }).get();
            }
        }
        double const ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0)
                              .count();

        eng.request_shutdown();
        engine_done.get();

        std::size_t produced = 0;
        for (auto const& s : out.sessions)
            for (auto const& g : s.generated)
                produced += g.size();

        // Every turn after the first must find its session's KV cache.
        engine_result const& er = eng.result();
        int const want_reuse = n * static_cast<int>(all[0].turns.size() - 1);
        out.ok = er.decode_failures == 0 && er.residual_kv_ok &&
            er.error.empty() && er.session_reuse_admitted_count == want_reuse;
        std::printf("RUN mode=%s run=%d ok=%d ms=%.0f tokens=%zu "
                    "tokens_per_s=%.1f kv_reuse=%d/%d decode_failures=%d%s%s\n",
            together ? "together" : "alone", run, out.ok ? 1 : 0, ms, produced,
            1000.0 * static_cast<double>(produced) / ms,
            er.session_reuse_admitted_count, want_reuse, er.decode_failures,
            er.error.empty() ? "" : " error=", er.error.c_str());
        std::fflush(stdout);
    }
    llama_free(ctx);
    return out;
}

// Logits after prefix, computed in one prefill on a fresh context.
std::vector<float> logits_after(llama_model* model, ggml_threadpool* pool,
    options const& o, tokens prefix)
{
    llama_context* ctx = make_context(model, pool, o.threads, 1);
    if (llama_decode(ctx,
            llama_batch_get_one(
                prefix.data(), static_cast<int32_t>(prefix.size()))) != 0)
    {
        fail("decode failed while computing a logit gap");
    }
    float const* l = llama_get_logits_ith(ctx, -1);
    if (l == nullptr)
        fail("no logits while computing a logit gap");
    std::vector<float> out(
        l, l + llama_vocab_n_tokens(llama_model_get_vocab(model)));
    llama_free(ctx);
    return out;
}

// Compare a run with the reference; print each session's first difference.
// Returns the number of sessions that differ.
int compare(llama_model* model, ggml_threadpool* pool, options const& o,
    std::vector<session> const& all, run_output const& ref,
    run_output const& got, char const* mode, int run)
{
    int differ = 0;
    for (std::size_t s = 0; s != all.size(); ++s)
    {
        for (std::size_t t = 0; t != all[s].turns.size(); ++t)
        {
            tokens const& a = ref.sessions[s].generated[t];
            tokens const& b = got.sessions[s].generated[t];
            if (a == b)
                continue;
            ++differ;
            std::size_t i = 0;
            while (i < a.size() && i < b.size() && a[i] == b[i])
                ++i;
            std::printf("DIFF mode=%s run=%d session=%s turn=%zu index=%zu",
                mode, run, all[s].name.c_str(), t, i);
            if (i < a.size() && i < b.size())
            {
                tokens prefix = ref.sessions[s].prompts[t];
                prefix.insert(prefix.end(), a.begin(),
                    a.begin() + static_cast<std::ptrdiff_t>(i));
                std::vector<float> const l =
                    logits_after(model, pool, o, std::move(prefix));
                std::printf(" ref=%d got=%d gap=%.5f top=%.5f\n", a[i], b[i],
                    l[a[i]] - l[b[i]], *std::max_element(l.begin(), l.end()));
            }
            else
            {
                std::printf(" one run ended the turn here\n");
            }
            std::fflush(stdout);
            break;    // later turns of this session start from other tokens
        }
    }
    return differ;
}

int run_all(options const& o)
{
    int const worker_cpu = hpx::async([] { return sched_getcpu(); }).get();
    std::vector<int> const cpus = choose_cores(worker_cpu, o.threads);
    std::printf("=== threads: hpx_workers=%zu worker_cpu=%d compute_threads=%d "
                "pool_cpus=",
        hpx::get_num_worker_threads(), worker_cpu, o.threads);
    for (std::size_t i = 0; i != cpus.size(); ++i)
        std::printf("%s%d", i ? "," : "", cpus[i]);
    std::printf("\n");
    if (hpx::get_num_worker_threads() != 1)
        fail("expected one HPX worker");

    llama_log_set(
        [](ggml_log_level level, char const* text, void*) {
            if (level == GGML_LOG_LEVEL_ERROR)
                std::fputs(text, stderr);
        },
        nullptr);
    llama_backend_init();
    llama_model* model = llama_model_load_from_file(
        o.model.c_str(), llama_model_default_params());
    if (model == nullptr)
        fail("cannot load " + o.model);
    std::vector<session> const all =
        load_sessions(o.sessions, llama_model_get_vocab(model));
    ggml_threadpool* pool = make_pool(cpus);

    std::printf("=== workload: sessions=%zu turns=%zu max_new=%d runs=%d\n",
        all.size(), all[0].turns.size(), o.max_new, o.runs);
    std::fflush(stdout);

    run_output const ref = run_once(model, pool, o, all, false, 0);
    int bad = ref.ok ? 0 : 1;
    int alone_same = 1;    // the reference itself
    int together_same = 0;
    int together_sessions_differ = 0;
    for (int r = 1; r < o.runs; ++r)
    {
        run_output const got = run_once(model, pool, o, all, false, r);
        bad += got.ok ? 0 : 1;
        if (compare(model, pool, o, all, ref, got, "alone", r) == 0)
            ++alone_same;
    }
    for (int r = 0; r < o.runs; ++r)
    {
        run_output const got = run_once(model, pool, o, all, true, r);
        bad += got.ok ? 0 : 1;
        int const d = compare(model, pool, o, all, ref, got, "together", r);
        together_sessions_differ += d;
        if (d == 0)
            ++together_same;
    }

    bool const pass = bad == 0 && alone_same == o.runs;
    std::printf("SUMMARY alone_identical=%d/%d together_identical=%d/%d "
                "together_sessions_differ=%d/%zu bad_runs=%d\n",
        alone_same, o.runs, together_same, o.runs, together_sessions_differ,
        all.size() * static_cast<std::size_t>(o.runs), bad);
    std::printf("C2 %s\n", pass ? "PASS" : "FAIL");
    std::fflush(stdout);

    cpu_backend_function<decltype(ggml_threadpool_free)>(
        "ggml_threadpool_free")(pool);
    llama_model_free(model);
    llama_backend_free();
    return pass ? 0 : 1;
}

}    // namespace

int main(int argc, char** argv)
{
    options const o = parse(argc, argv);

    // Under Slurm, HPX takes the thread count from the batch environment and
    // ignores hpx.os_threads unless told not to. "!=" sets an entry that HPX's
    // default configuration does not list.
    hpx::init_params init;
    init.cfg = {"hpx.ignore_batch_env!=1", "hpx.os_threads=1"};
    if (!hpx::start(nullptr, 0, nullptr, init))
        fail("hpx::start failed");

    int rc = 1;
    try
    {
        rc = run_all(o);
    }
    catch (std::exception const& e)
    {
        fail(e.what());
    }
    hpx::post([] { hpx::finalize(); });
    hpx::stop();
    return rc;
}
