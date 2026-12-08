// Stage 3, step 3 (C3 and C4): can a fresh engine in another process take over
// a session and continue with the tokens of the uninterrupted run?
//
// Two processes, one after the other, share a directory:
//
//   --role donor   plays every session to the end, one at a time, and exports
//                  each session's tokens and KV state after every turn but the
//                  last. Its own tokens are the reference.
//   --role spare   for every turn that was exported (the cut), continues every
//                  session from there on a fresh engine and compares the rest
//                  with the reference.
//
// The spare continues in two ways (method) and from two points:
//
//   snapshot   import the exported KV state, prefill what comes after it (R2)
//   recompute  prefill the whole session (R1)
//
//   boundary   the failure hit between turns: resume with the next prompt
//   midturn    the failure hit while the next turn was generating: half of its
//              tokens were already delivered, resume after them
//
// C3 asks for snapshot at a boundary to match in every run. The other three
// combinations are recorded, with the logit gap at each first difference.

#include "session_common.hpp"

namespace {

struct options
{
    std::string role;
    std::string dir;
    std::string model;
    std::string sessions;
    int run = 0;
    int threads = 8;
    int max_new = 64;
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
        if (a == "--role")
            o.role = v;
        else if (a == "--dir")
            o.dir = v;
        else if (a == "--model")
            o.model = v;
        else if (a == "--sessions")
            o.sessions = v;
        else if (a == "--run")
            o.run = std::atoi(v.c_str());
        else if (a == "--threads")
            o.threads = std::atoi(v.c_str());
        else if (a == "--max-new")
            o.max_new = std::atoi(v.c_str());
        else
            fail("unknown option " + a);
    }
    if ((o.role != "donor" && o.role != "spare") || o.dir.empty() ||
        o.model.empty() || o.sessions.empty() || o.threads < 1 || o.max_new < 1)
    {
        fail("usage: --role donor|spare --dir <dir> --model <gguf> "
             "--sessions <file> [--run N] [--threads N] [--max-new N]");
    }
    return o;
}

std::int64_t now_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void append(tokens& to, tokens const& from)
{
    to.insert(to.end(), from.begin(), from.end());
}

///////////////////////////////////////////////////////////////////////////////
// Files shared by the two processes

std::string snapshot_path(options const& o, session const& s, std::size_t turn)
{
    return o.dir + "/" + s.name + "." + std::to_string(turn) + ".kv";
}

template <typename T>
void write_vector(std::ofstream& out, std::vector<T> const& v)
{
    std::uint64_t const n = v.size();
    out.write(reinterpret_cast<char const*>(&n), sizeof(n));
    out.write(reinterpret_cast<char const*>(v.data()),
        static_cast<std::streamsize>(n * sizeof(T)));
}

template <typename T>
void read_vector(std::ifstream& in, std::vector<T>& v)
{
    std::uint64_t n = 0;
    in.read(reinterpret_cast<char*>(&n), sizeof(n));
    if (!in)
        return;
    v.resize(n);
    in.read(reinterpret_cast<char*>(v.data()),
        static_cast<std::streamsize>(n * sizeof(T)));
}

void write_snapshot(std::string const& path, session_snapshot const& snap)
{
    std::ofstream out(path, std::ios::binary);
    write_vector(out, snap.tokens);
    write_vector(out, snap.kv);
    out.close();
    if (!out)
        fail("cannot write " + path);
}

session_snapshot read_snapshot(std::string const& path, std::string const& name)
{
    std::ifstream in(path, std::ios::binary);
    session_snapshot snap;
    snap.session_id = name;
    read_vector(in, snap.tokens);
    read_vector(in, snap.kv);
    if (!in)
        fail("cannot read " + path);
    return snap;
}

// One line per turn: <session> <turn> <count> <token>...
void write_reference(options const& o, std::vector<session> const& sessions,
    std::vector<std::vector<tokens>> const& generated)
{
    std::ofstream out(o.dir + "/reference.txt");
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

std::vector<std::vector<tokens>> read_reference(
    options const& o, std::vector<session> const& sessions)
{
    std::ifstream in(o.dir + "/reference.txt");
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

///////////////////////////////////////////////////////////////////////////////

request_result ask(engine& eng, std::string const& name, int request_id,
    tokens const& prompt, int max_new)
{
    submit_request req;
    req.request_id = request_id;
    req.prompt_tokens = prompt;
    req.decode_budget = max_new;
    req.session_id = name;
    req.want_stream = true;    // the engine then records the first token's time
    submit_handle h = eng.submit_request(std::move(req));
    request_result r = h.result.get();
    if (r.status != request_status::completed)
        fail(name + ": request did not complete");
    return r;
}

// Shut the engine down and check that it ended cleanly.
bool finish(engine& eng, hpx::future<void>& done)
{
    eng.request_shutdown();
    done.get();
    engine_result const& er = eng.result();
    if (!er.error.empty())
        std::printf("ENGINE_ERROR %s\n", er.error.c_str());
    return er.error.empty() && er.decode_failures == 0 && er.residual_kv_ok;
}

int run_donor(lab const& l, options const& o)
{
    llama_context* ctx =
        make_context(l, static_cast<int>(l.sessions.size()));
    std::vector<std::vector<tokens>> generated(l.sessions.size());
    bool ok = true;
    {
        engine eng(session_engine_options(l, ctx));
        hpx::future<void> done = hpx::async([&] { eng.run(); });

        for (std::size_t s = 0; s != l.sessions.size(); ++s)
        {
            session const& se = l.sessions[s];
            tokens history;
            for (std::size_t t = 0; t != se.turns.size(); ++t)
            {
                append(history, se.turns[t]);
                request_result const r = ask(eng, se.name,
                    static_cast<int>(s * 100 + t + 1), history, o.max_new);
                ok = ok &&
                    (t == 0 ||
                        r.admission_src == admission_source::session_reuse);
                append(history, r.generated_tokens);
                generated[s].push_back(r.generated_tokens);

                if (t + 1 == se.turns.size())
                    continue;
                std::int64_t const t0 = now_us();
                session_snapshot const snap = eng.export_session(se.name).get();
                double const ms = static_cast<double>(now_us() - t0) / 1000.0;
                if (snap.tokens.size() > history.size() ||
                    !std::equal(snap.tokens.begin(), snap.tokens.end(),
                        history.begin()))
                {
                    fail(se.name + ": snapshot tokens are not the session's");
                }
                write_snapshot(snapshot_path(o, se, t), snap);
                std::printf("EXPORT run=%d session=%s turn=%zu tokens=%zu "
                            "bytes=%zu export_ms=%.2f\n",
                    o.run, se.name.c_str(), t, snap.tokens.size(),
                    snap.kv.size(), ms);
            }
        }
        ok = finish(eng, done) && ok;
    }
    llama_free(ctx);
    write_reference(o, l.sessions, generated);
    std::printf("DONOR run=%d ok=%d\n", o.run, ok ? 1 : 0);
    return ok ? 0 : 1;
}

struct difference
{
    std::size_t session;
    std::size_t turn;
    tokens prompt;
    tokens got;
};

// Continue every session after turn cut on a fresh engine.
bool run_case(lab const& l, options const& o,
    std::vector<std::vector<tokens>> const& ref, bool snapshot, bool midturn,
    std::size_t cut)
{
    char const* const method = snapshot ? "snapshot" : "recompute";
    char const* const point = midturn ? "midturn" : "boundary";

    llama_context* ctx =
        make_context(l, static_cast<int>(l.sessions.size()));
    std::vector<difference> differences;
    bool ok = true;
    {
        engine_options opts = session_engine_options(l, ctx);
        opts.lib.enable_responsiveness_timing = true;
        engine eng(std::move(opts));
        hpx::future<void> done = hpx::async([&] { eng.run(); });

        for (std::size_t s = 0; s != l.sessions.size(); ++s)
        {
            session const& se = l.sessions[s];
            tokens history;
            for (std::size_t t = 0; t <= cut; ++t)
            {
                append(history, se.turns[t]);
                append(history, ref[s][t]);
            }

            session_snapshot snap;
            if (snapshot)
                snap = read_snapshot(snapshot_path(o, se, cut), se.name);
            std::size_t const kv_tokens = snap.tokens.size();
            std::size_t const kv_bytes = snap.kv.size();

            bool equal = true;
            bool reused = false;
            std::size_t prompt_tokens = 0;
            double import_ms = 0;
            double first_token_ms = -1;
            for (std::size_t t = cut + 1; t != se.turns.size() && equal; ++t)
            {
                append(history, se.turns[t]);
                tokens const turn_prompt = history;

                // Tokens of this turn delivered before the failure.
                tokens got;
                bool const resumed = t == cut + 1;
                if (resumed && midturn)
                {
                    got.assign(ref[s][t].begin(),
                        ref[s][t].begin() +
                            static_cast<std::ptrdiff_t>(ref[s][t].size() / 2));
                    append(history, got);
                }

                std::int64_t const t0 = now_us();
                if (resumed && snapshot)
                {
                    eng.import_session(std::move(snap)).get();
                    import_ms = static_cast<double>(now_us() - t0) / 1000.0;
                }
                request_result const r =
                    ask(eng, se.name, static_cast<int>(s * 100 + t + 1),
                        history, o.max_new - static_cast<int>(got.size()));
                if (resumed)
                {
                    prompt_tokens = history.size();
                    reused =
                        r.admission_src == admission_source::session_reuse;
                    if (r.t_first_publish_us >= 0)
                    {
                        first_token_ms =
                            static_cast<double>(r.t_first_publish_us - t0) /
                            1000.0;
                    }
                }
                append(history, r.generated_tokens);
                append(got, r.generated_tokens);
                equal = got == ref[s][t];
                if (!equal)
                    differences.push_back({s, t, turn_prompt, got});
            }
            // The KV cache must come from the snapshot, and only from it.
            ok = ok && reused == snapshot;

            std::printf("RESUME run=%d method=%s point=%s cut=%zu session=%s "
                        "equal=%d reused=%d prompt=%zu prefilled=%zu bytes=%zu "
                        "import_ms=%.2f first_token_ms=%.1f\n",
                o.run, method, point, cut, se.name.c_str(), equal ? 1 : 0,
                reused ? 1 : 0, prompt_tokens, prompt_tokens - kv_tokens,
                kv_bytes, import_ms, first_token_ms);
            std::fflush(stdout);
        }
        ok = finish(eng, done) && ok;
    }
    llama_free(ctx);

    // The engine has stopped, so the thread pool is free for this.
    for (difference const& d : differences)
    {
        std::printf("DIFF run=%d method=%s point=%s cut=%zu session=%s turn=%zu",
            o.run, method, point, cut, l.sessions[d.session].name.c_str(),
            d.turn);
        print_difference(l, d.prompt, ref[d.session][d.turn], d.got);
    }
    if (!ok)
    {
        std::printf("BAD run=%d method=%s point=%s cut=%zu\n", o.run, method,
            point, cut);
    }
    return ok;
}

int run_spare(lab const& l, options const& o)
{
    std::vector<std::vector<tokens>> const ref = read_reference(o, l.sessions);
    bool ok = true;
    for (std::size_t cut = 0; cut + 1 != l.sessions[0].turns.size(); ++cut)
    {
        for (bool midturn : {false, true})
        {
            for (bool snapshot : {true, false})
                ok = run_case(l, o, ref, snapshot, midturn, cut) && ok;
        }
    }
    std::printf("SPARE run=%d ok=%d\n", o.run, ok ? 1 : 0);
    return ok ? 0 : 1;
}

}    // namespace

int main(int argc, char** argv)
{
    options const o = parse(argc, argv);
    return with_hpx([&] {
        lab l = open_lab(o.model, o.sessions, o.threads);
        if (l.sessions[0].turns.size() < 2)
            fail("a handover needs sessions of at least two turns");
        int const rc = o.role == "donor" ? run_donor(l, o) : run_spare(l, o);
        std::fflush(stdout);
        close_lab(l);
        return rc;
    });
}
