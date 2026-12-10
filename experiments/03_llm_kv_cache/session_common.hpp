// Shared by the stage 3 programs: the session fixtures, llama.cpp setup and
// thread placement.
//
// Threads: HPX pins each worker to one core. The engine task computes on a
// worker; llama.cpp's other compute threads get one core each through an
// explicit thread pool, because by default they inherit the worker's core.

#pragma once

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

using tokens = std::vector<llama_token>;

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

[[noreturn]] inline void fail(std::string const& what)
{
    std::printf("ERROR %s\n", what.c_str());
    std::fflush(stdout);
    // An engine may still be decoding: leave without freeing its context.
    std::_Exit(1);
}

// Fixtures: one line per turn, "<session> <user message>". A line
// "@context <tokens> <file>" before them puts the first <tokens> tokens of a
// note made from <file> (relative to the fixtures) in front of every session,
// so that sessions can be made longer without changing their questions.
inline std::vector<session> load_sessions(
    std::string const& path, llama_vocab const* vocab)
{
    std::ifstream in(path);
    if (!in)
        fail("cannot read " + path);
    std::vector<session> all;
    tokens context;
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#')
            continue;
        if (line.rfind("@context ", 0) == 0)
        {
            std::istringstream ss(line.substr(9));
            std::size_t n = 0;
            std::string file;
            if (!(ss >> n >> file) || !all.empty())
                fail("bad @context line in " + path);
            if (file[0] != '/')
                file = path.substr(0, path.find_last_of('/') + 1) + file;
            std::ifstream f(file);
            std::stringstream text;
            text << f.rdbuf();
            if (!f)
                fail("cannot read " + file);
            context = common_tokenize(vocab,
                "User: Here are some notes about a town.\n" + text.str(), true,
                false);
            if (context.size() < n)
            {
                fail(file + " has " + std::to_string(context.size()) +
                    " tokens, fewer than " + std::to_string(n));
            }
            context.resize(n);
            continue;
        }
        auto const sp = line.find(' ');
        if (sp == std::string::npos)
            fail("bad line in " + path + ": " + line);
        std::string const name = line.substr(0, sp);
        auto it = std::find_if(all.begin(), all.end(),
            [&](session const& s) { return s.name == name; });
        if (it == all.end())
            it = all.insert(all.end(), session{name, {}});
        bool const first = it->turns.empty();
        bool const note = first && !context.empty();
        std::string const text = std::string(first && !note ? "" : "\n") +
            "User: " + line.substr(sp + 1) + "\nAssistant:";
        tokens t = note ? context : tokens();
        tokens const own = common_tokenize(vocab, text, first && !note, false);
        t.insert(t.end(), own.begin(), own.end());
        it->turns.push_back(std::move(t));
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

inline std::set<int> parse_cpulist(std::string const& text)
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

inline std::set<int> read_cpulist(std::string const& path)
{
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return parse_cpulist(line);
}

// n cores on the NUMA node of worker_cpu, one hardware thread per core,
// without the worker's own core.
inline std::vector<int> choose_cores(int worker_cpu, int n)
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

// The thread that calls llama_decode is compute thread 0; the pool starts the
// other threads - 1, each on its own core of cpus. llama.cpp pins the calling
// thread to the next core of the list, wrapping around.
inline ggml_threadpool* make_pool(std::vector<int> const& cpus, int threads)
{
    auto* const pool_new =
        cpu_backend_function<decltype(ggml_threadpool_new)>(
            "ggml_threadpool_new");
    ggml_threadpool_params p = ggml_threadpool_params_default(threads);
    for (int c : cpus)
        p.cpumask[c] = true;
    p.strict_cpu = true;    // one core per thread
    return pool_new(&p);
}

///////////////////////////////////////////////////////////////////////////////
// Model, thread pool and sessions, loaded once per process

struct lab
{
    llama_model* model = nullptr;
    ggml_threadpool* pool = nullptr;
    int threads = 0;
    std::vector<session> sessions;

    llama_vocab const* vocab() const
    {
        return llama_model_get_vocab(model);
    }
    int n_vocab() const
    {
        return llama_vocab_n_tokens(vocab());
    }
};

// Load the model and the sessions, and start the thread pool on pool_cpus.
inline lab load_lab(std::string const& model, std::string const& sessions,
    int threads, std::vector<int> const& pool_cpus)
{
    llama_log_set(
        [](ggml_log_level level, char const* text, void*) {
            if (level == GGML_LOG_LEVEL_ERROR)
                std::fputs(text, stderr);
        },
        nullptr);
    llama_backend_init();

    lab l;
    l.threads = threads;
    l.model = llama_model_load_from_file(
        model.c_str(), llama_model_default_params());
    if (l.model == nullptr)
        fail("cannot load " + model);
    l.sessions = load_sessions(sessions, l.vocab());
    l.pool = make_pool(pool_cpus, threads);
    return l;
}

// For programs with one HPX worker. Call after HPX has started: the pool
// avoids the HPX worker's core.
inline lab open_lab(
    std::string const& model, std::string const& sessions, int threads)
{
    int const worker_cpu = hpx::async([] { return sched_getcpu(); }).get();
    std::vector<int> const cpus = choose_cores(worker_cpu, threads);
    std::printf("=== threads: hpx_workers=%zu worker_cpu=%d compute_threads=%d "
                "pool_cpus=",
        static_cast<std::size_t>(hpx::get_num_worker_threads()), worker_cpu,
        threads);
    for (std::size_t i = 0; i != cpus.size(); ++i)
        std::printf("%s%d", i ? "," : "", cpus[i]);
    std::printf("\n");
    if (hpx::get_num_worker_threads() != 1)
        fail("expected one HPX worker");

    return load_lab(model, sessions, threads, cpus);
}

inline void close_lab(lab& l)
{
    cpu_backend_function<decltype(ggml_threadpool_free)>(
        "ggml_threadpool_free")(l.pool);
    llama_model_free(l.model);
    llama_backend_free();
}

inline llama_context* make_context(lab const& l, int n_seq)
{
    llama_context_params p = llama_context_default_params();
    p.n_ctx = 2048u * static_cast<uint32_t>(n_seq);    // 2048 per session
    // A batch can hold the whole context: the engine puts every new prompt
    // into one batch. llama.cpp still computes it in pieces of n_ubatch (512),
    // so this does not change any result.
    p.n_batch = p.n_ctx;
    p.n_seq_max = static_cast<uint32_t>(n_seq);
    p.n_threads = l.threads;
    p.n_threads_batch = l.threads;
    llama_context* ctx = llama_init_from_model(l.model, p);
    if (ctx == nullptr)
        fail("context creation failed");
    llama_attach_threadpool(ctx, l.pool, l.pool);
    return ctx;
}

// Options for an engine with one slot per session.
inline engine_options session_engine_options(lab const& l, llama_context* ctx)
{
    int const n = static_cast<int>(l.sessions.size());
    engine_options o;
    o.lib.ctx = ctx;
    o.lib.vocab = l.vocab();
    o.lib.n_vocab = l.n_vocab();
    o.lib.batch_capacity = 2048 * n;    // the whole context, as n_batch
    o.lib.n_seq_max = n;
    o.lib.initial_idle_slots = n;
    o.lib.keep_alive = true;
    return o;
}

// The tokens of the uninterrupted run, in <dir>/reference.txt. One line per
// turn: <session> <turn> <count> <token>...
inline void write_reference(std::string const& dir,
    std::vector<session> const& sessions,
    std::vector<std::vector<tokens>> const& generated)
{
    std::ofstream out(dir + "/reference.txt");
    for (std::size_t s = 0; s != sessions.size(); ++s)
    {
        for (std::size_t t = 0; t != generated[s].size(); ++t)
        {
            out << sessions[s].name << ' ' << t << ' ' << generated[s][t].size();
            for (llama_token k : generated[s][t])
                out << ' ' << k;
            out << '\n';
        }
    }
    out.close();
    if (!out)
        fail("cannot write the reference");
}

inline std::vector<std::vector<tokens>> read_reference(
    std::string const& dir, std::vector<session> const& sessions)
{
    std::ifstream in(dir + "/reference.txt");
    std::vector<std::vector<tokens>> generated(sessions.size());
    for (std::size_t s = 0; s != sessions.size(); ++s)
    {
        for (std::size_t t = 0; t != sessions[s].turns.size(); ++t)
        {
            std::string name;
            std::size_t turn = 0;
            std::size_t count = 0;
            in >> name >> turn >> count;
            if (!in || name != sessions[s].name || turn != t)
                fail("the reference does not match the sessions");
            tokens g(count);
            for (llama_token& k : g)
                in >> k;
            if (!in)
                fail("the reference is incomplete");
            generated[s].push_back(std::move(g));
        }
    }
    return generated;
}

// Logits after prefix, computed in one prefill on a fresh context.
inline std::vector<float> logits_after(lab const& l, tokens prefix)
{
    llama_context* ctx = make_context(l, 1);
    if (llama_decode(ctx,
            llama_batch_get_one(
                prefix.data(), static_cast<int32_t>(prefix.size()))) != 0)
    {
        fail("decode failed while computing a logit gap");
    }
    float const* p = llama_get_logits_ith(ctx, -1);
    if (p == nullptr)
        fail("no logits while computing a logit gap");
    std::vector<float> out(p, p + l.n_vocab());
    llama_free(ctx);
    return out;
}

// Print where two token sequences first differ and how close the choice was:
// the logit gap between the two tokens after prompt and the shared tokens.
inline void print_difference(
    lab const& l, tokens const& prompt, tokens const& ref, tokens const& got)
{
    std::size_t i = 0;
    while (i < ref.size() && i < got.size() && ref[i] == got[i])
        ++i;
    std::printf(" index=%zu", i);
    if (i < ref.size() && i < got.size())
    {
        tokens prefix = prompt;
        prefix.insert(prefix.end(), ref.begin(),
            ref.begin() + static_cast<std::ptrdiff_t>(i));
        std::vector<float> const logits = logits_after(l, std::move(prefix));
        std::printf(" ref=%d got=%d gap=%.5f top=%.5f\n", ref[i], got[i],
            logits[ref[i]] - logits[got[i]],
            *std::max_element(logits.begin(), logits.end()));
    }
    else
    {
        std::printf(" one run ended the turn here\n");
    }
    std::fflush(stdout);
}

// Start HPX with one worker, run f, stop HPX; returns f's result.
template <typename F>
int with_hpx(F&& f)
{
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
        rc = f();
    }
    catch (std::exception const& e)
    {
        fail(e.what());
    }
    hpx::post([] { hpx::finalize(); });
    hpx::stop();
    return rc;
}
