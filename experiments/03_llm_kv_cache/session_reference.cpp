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

#include "session_common.hpp"

namespace {

struct options
{
    std::string model;
    std::string sessions;
    int runs = 2;
    int threads = 8;
    int max_new = 64;
};

struct run_output
{
    std::vector<session_output> sessions;
    bool ok = false;
};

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

run_output run_once(lab const& l, options const& o, bool together, int run)
{
    std::vector<session> const& all = l.sessions;
    int const n = static_cast<int>(all.size());
    llama_context* ctx = make_context(l, n);

    run_output out;
    out.sessions.resize(all.size());
    {
        auto const t0 = std::chrono::steady_clock::now();
        engine eng(session_engine_options(l, ctx));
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

// Compare a run with the reference; print each session's first difference.
// Returns the number of sessions that differ.
int compare(lab const& l, run_output const& ref, run_output const& got,
    char const* mode, int run)
{
    int differ = 0;
    for (std::size_t s = 0; s != l.sessions.size(); ++s)
    {
        for (std::size_t t = 0; t != l.sessions[s].turns.size(); ++t)
        {
            tokens const& a = ref.sessions[s].generated[t];
            tokens const& b = got.sessions[s].generated[t];
            if (a == b)
                continue;
            ++differ;
            std::printf("DIFF mode=%s run=%d session=%s turn=%zu", mode, run,
                l.sessions[s].name.c_str(), t);
            print_difference(l, ref.sessions[s].prompts[t], a, b);
            break;    // later turns of this session start from other tokens
        }
    }
    return differ;
}

int run_all(options const& o)
{
    lab l = open_lab(o.model, o.sessions, o.threads);
    std::printf("=== workload: sessions=%zu turns=%zu max_new=%d runs=%d\n",
        l.sessions.size(), l.sessions[0].turns.size(), o.max_new, o.runs);
    std::fflush(stdout);

    run_output const ref = run_once(l, o, false, 0);
    int bad = ref.ok ? 0 : 1;
    int alone_same = 1;    // the reference itself
    int together_same = 0;
    int together_sessions_differ = 0;
    for (int r = 1; r < o.runs; ++r)
    {
        run_output const got = run_once(l, o, false, r);
        bad += got.ok ? 0 : 1;
        if (compare(l, ref, got, "alone", r) == 0)
            ++alone_same;
    }
    for (int r = 0; r < o.runs; ++r)
    {
        run_output const got = run_once(l, o, true, r);
        bad += got.ok ? 0 : 1;
        int const d = compare(l, ref, got, "together", r);
        together_sessions_differ += d;
        if (d == 0)
            ++together_same;
    }

    bool const pass = bad == 0 && alone_same == o.runs;
    std::printf("SUMMARY alone_identical=%d/%d together_identical=%d/%d "
                "together_sessions_differ=%d/%zu bad_runs=%d\n",
        alone_same, o.runs, together_same, o.runs, together_sessions_differ,
        l.sessions.size() * static_cast<std::size_t>(o.runs), bad);
    std::printf("C2 %s\n", pass ? "PASS" : "FAIL");
    std::fflush(stdout);

    close_lab(l);
    return pass ? 0 : 1;
}

}    // namespace

int main(int argc, char** argv)
{
    options const o = parse(argc, argv);
    return with_hpx([&] { return run_all(o); });
}
