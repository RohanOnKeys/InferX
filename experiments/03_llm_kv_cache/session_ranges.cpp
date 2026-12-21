// Session ranges: can a fresh engine rebuild a session from the range parts
// another engine exported turn by turn, and continue with the tokens of the
// uninterrupted run?
//
// Two processes, one after the other, share a directory:
//
//   --role donor   plays every session to the end, one at a time. After every
//                  turn it exports the part that turn added, [end of the last
//                  part, tokens now), and writes it to the directory. It also
//                  exports the whole range and the full snapshot, to compare
//                  sizes and the engine's time, and checks two things byte for
//                  byte: the part equals one cut out of the full snapshot, and
//                  the parts so far merge into the whole range. Its own tokens
//                  are the reference. With --write 0 no part is written, for
//                  runs without a spare.
//   --role spare   for every turn but the last (the cut), starts a fresh
//                  engine, imports each session's parts up to the cut and
//                  continues the session; compares the rest with the
//                  reference. Imports the parts one at a time (stepwise) and
//                  in one call (oneshot). Then imports every part of every
//                  session and compares the state with the donor's whole
//                  range, and checks that bad or misplaced parts are refused
//                  and leave the session as it was.
//
// The C3 check for ranges: every continued session equals the reference.

#include "session_common.hpp"

#include <functional>
#include <iterator>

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
    bool write = true;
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
        else if (a == "--write")
            o.write = v != "0";
        else
            fail("unknown option " + a);
    }
    if ((o.role != "donor" && o.role != "spare") || o.dir.empty() ||
        o.model.empty() || o.sessions.empty() || o.threads < 1 || o.max_new < 1)
    {
        fail("usage: --role donor|spare --dir <dir> --model <gguf> "
             "--sessions <file> [--run N] [--threads N] [--max-new N] "
             "[--write 0|1]");
    }
    return o;
}

std::int64_t now_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

double ms_since(std::int64_t t0)
{
    return static_cast<double>(now_us() - t0) / 1000.0;
}

void append(tokens& to, tokens const& from)
{
    to.insert(to.end(), from.begin(), from.end());
}

///////////////////////////////////////////////////////////////////////////////
// Parts on disk: exactly the bytes a part travels as.

std::string part_path(options const& o, session const& s, std::size_t turn)
{
    return o.dir + "/" + s.name + "." + std::to_string(turn) + ".part";
}

std::string whole_path(options const& o, session const& s)
{
    return o.dir + "/" + s.name + ".whole.part";
}

void write_part(std::string const& path, session_part const& part)
{
    std::vector<uint8_t> const bytes = session_part_to_bytes(part);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<char const*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out)
        fail("cannot write " + path);
}

session_part read_part(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        fail("cannot read " + path);
    std::vector<uint8_t> const bytes(
        (std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    session_part part = session_part_from_bytes(bytes.data(), bytes.size());
    std::string const problem = session_part_check(part);
    if (!problem.empty())
        fail(path + ": " + problem);
    return part;
}

std::size_t wire_bytes(session_part const& part)
{
    return 92 + part.header.session_id.size() + part.payload.size();
}

bool same_part(session_part const& a, session_part const& b)
{
    session_part_header const& x = a.header;
    session_part_header const& y = b.header;
    return x.format_version == y.format_version &&
        x.session_id == y.session_id && x.from == y.from && x.to == y.to &&
        x.model_id == y.model_id && x.layout == y.layout &&
        x.prefix_hash == y.prefix_hash && x.payload_bytes == y.payload_bytes &&
        x.payload_checksum == y.payload_checksum &&
        x.header_checksum == y.header_checksum && a.payload == b.payload;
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

// What the engine holds for a session: absent, or its tokens and KV state.
struct held
{
    bool present = false;
    tokens toks;
    std::vector<uint8_t> kv;

    bool operator==(held const& o) const
    {
        return present == o.present && toks == o.toks && kv == o.kv;
    }
};

held state_of(engine& eng, std::string const& name)
{
    try
    {
        session_snapshot snap = eng.export_session(name).get();
        return {true, std::move(snap.tokens), std::move(snap.kv)};
    }
    catch (std::exception const&)
    {
        return {};
    }
}

// Run a call that must be refused; check that the session is unchanged.
bool refusal(options const& o, char const* check, engine& eng,
    std::string const& name, std::function<void()> const& call)
{
    held const before = state_of(eng, name);
    bool refused = false;
    std::string reason;
    try
    {
        call();
    }
    catch (std::exception const& e)
    {
        refused = true;
        reason = e.what();
    }
    bool const untouched = state_of(eng, name) == before;
    std::printf("REFUSE run=%d check=%s refused=%d untouched=%d reason=%s\n",
        o.run, check, refused ? 1 : 0, untouched ? 1 : 0, reason.c_str());
    std::fflush(stdout);
    return refused && untouched;
}

int run_donor(lab const& l, options const& o)
{
    llama_context* ctx =
        make_context(l, static_cast<int>(l.sessions.size()));
    std::vector<std::vector<tokens>> generated(l.sessions.size());
    std::vector<uint32_t> final_tokens(l.sessions.size(), 0);
    bool ok = true;
    {
        engine eng(session_engine_options(l, ctx));
        hpx::future<void> done = hpx::async([&] { eng.run(); });

        for (std::size_t s = 0; s != l.sessions.size(); ++s)
        {
            session const& se = l.sessions[s];
            tokens history;
            std::vector<session_part> parts;
            uint32_t end = 0;
            session_part whole;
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

                // The full snapshot, as in step 3: its size, and how many
                // tokens are in the KV cache now.
                std::int64_t t0 = now_us();
                session_snapshot const snap =
                    eng.export_session(se.name).get();
                double const snapshot_ms = ms_since(t0);
                if (snap.tokens.size() > history.size() ||
                    !std::equal(snap.tokens.begin(), snap.tokens.end(),
                        history.begin()))
                {
                    fail(se.name + ": snapshot tokens are not the session's");
                }
                auto const n = static_cast<uint32_t>(snap.tokens.size());

                t0 = now_us();
                session_part part = eng.export_range(se.name, end, n).get();
                double const part_ms = ms_since(t0);
                whole = eng.export_range(se.name, 0, n).get();
                parts.push_back(part);
                bool const merged = same_part(session_parts_merge(parts), whole);
                // The full snapshot does not go through the range calls.
                session_seq_state const full = session_seq_state_parse(
                    snap.kv.data(), snap.kv.size(),
                    static_cast<uint32_t>(llama_model_n_head_kv(l.model)));
                bool const cut = same_part(
                    session_part_from_state(full, snap.tokens, se.name,
                        part.header.model_id, end, n),
                    part);
                ok = ok && merged && cut;
                if (o.write)
                    write_part(part_path(o, se, t), part);
                if (s == 0 && t == 0)
                {
                    session_kv_layout const& L = part.header.layout;
                    std::printf("=== part layout: n_layer=%u n_head_kv=%u "
                                "head_dim_k=%u head_dim_v=%u k_type=%d "
                                "v_type=%d v_trans=%u model_id=%016llx\n",
                        L.n_layer, L.n_head_kv, L.head_dim_k, L.head_dim_v,
                        L.k_type, L.v_type, L.v_trans,
                        static_cast<unsigned long long>(part.header.model_id));
                }
                std::printf("RANGE run=%d session=%s turn=%zu from=%u to=%u "
                            "part_bytes=%zu whole_bytes=%zu snapshot_bytes=%zu "
                            "part_ms=%.2f snapshot_ms=%.2f "
                            "part_engine_ms=%.3f snapshot_engine_ms=%.3f "
                            "merged_equal=%d snapshot_equal=%d\n",
                    o.run, se.name.c_str(), t, end, n, wire_bytes(part),
                    wire_bytes(whole), snap.kv.size(), part_ms, snapshot_ms,
                    static_cast<double>(part.engine_us) / 1000.0,
                    static_cast<double>(snap.engine_us) / 1000.0,
                    merged ? 1 : 0, cut ? 1 : 0);
                std::fflush(stdout);
                end = n;
            }
            if (o.write)
                write_part(whole_path(o, se), whole);
            final_tokens[s] = end;
        }

        // export_range must refuse these and change nothing.
        std::string const name = l.sessions[0].name;
        uint32_t const n = final_tokens[0];
        bool refused = true;
        refused = refusal(o, "export_empty_range", eng, name,
                      [&] { eng.export_range(name, 3, 3).get(); }) &&
            refused;
        refused = refusal(o, "export_past_end", eng, name,
                      [&] { eng.export_range(name, 0, n + 1).get(); }) &&
            refused;
        refused = refusal(o, "export_unknown_session", eng, "no-such-session",
                      [&] { eng.export_range("no-such-session", 0, 1).get(); }) &&
            refused;
        ok = ok && refused;
        ok = finish(eng, done) && ok;
    }
    llama_free(ctx);
    write_reference(o.dir, l.sessions, generated);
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

using all_parts = std::vector<std::vector<session_part>>;

// Continue every session after turn cut on a fresh engine that rebuilt it
// from its parts 0 .. cut.
bool run_case(lab const& l, options const& o,
    std::vector<std::vector<tokens>> const& ref, all_parts const& parts,
    bool oneshot, std::size_t cut)
{
    char const* const method = oneshot ? "oneshot" : "stepwise";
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
            std::vector<session_part> const use(parts[s].begin(),
                parts[s].begin() + static_cast<std::ptrdiff_t>(cut + 1));

            std::int64_t const t_import = now_us();
            if (oneshot)
            {
                eng.import_parts(se.name, use).get();
            }
            else
            {
                eng.begin_import(se.name, use.front().header).get();
                for (session_part const& p : use)
                    eng.import_part(se.name, p).get();
            }
            double const import_ms = ms_since(t_import);

            // The parts must carry the session's own tokens.
            tokens carried;
            std::size_t bytes = 0;
            for (session_part const& p : use)
            {
                append(carried, session_part_tokens(p));
                bytes += wire_bytes(p);
            }
            bool const carried_ok = carried.size() <= history.size() &&
                std::equal(carried.begin(), carried.end(), history.begin());

            bool equal = true;
            bool reused = false;
            std::size_t prompt_tokens = 0;
            double first_token_ms = -1;
            for (std::size_t t = cut + 1; t != se.turns.size() && equal; ++t)
            {
                append(history, se.turns[t]);
                tokens const turn_prompt = history;
                bool const resumed = t == cut + 1;
                std::int64_t const t0 = now_us();
                request_result const r = ask(eng, se.name,
                    static_cast<int>(s * 100 + t + 1), history, o.max_new);
                if (resumed)
                {
                    prompt_tokens = history.size();
                    reused = r.admission_src == admission_source::session_reuse;
                    if (r.t_first_publish_us >= 0)
                    {
                        first_token_ms =
                            static_cast<double>(r.t_first_publish_us - t0) /
                            1000.0;
                    }
                }
                append(history, r.generated_tokens);
                equal = r.generated_tokens == ref[s][t];
                if (!equal)
                    differences.push_back({s, t, turn_prompt, r.generated_tokens});
            }
            // The KV cache must come from the parts.
            ok = ok && reused && carried_ok;

            std::printf("RESUME run=%d method=%s cut=%zu session=%s equal=%d "
                        "reused=%d carried_ok=%d parts=%zu kv_tokens=%zu "
                        "prompt=%zu prefilled=%zu part_bytes=%zu "
                        "import_ms=%.2f first_token_ms=%.1f\n",
                o.run, method, cut, se.name.c_str(), equal ? 1 : 0,
                reused ? 1 : 0, carried_ok ? 1 : 0, use.size(), carried.size(),
                prompt_tokens, prompt_tokens - carried.size(), bytes, import_ms,
                first_token_ms);
            std::fflush(stdout);
        }
        ok = finish(eng, done) && ok;
    }
    llama_free(ctx);

    // The engine has stopped, so the thread pool is free for this.
    for (difference const& d : differences)
    {
        std::printf("DIFF run=%d method=%s cut=%zu session=%s turn=%zu",
            o.run, method, cut, l.sessions[d.session].name.c_str(), d.turn);
        print_difference(l, d.prompt, ref[d.session][d.turn], d.got);
    }
    if (!ok)
        std::printf("BAD run=%d method=%s cut=%zu\n", o.run, method, cut);
    return ok;
}

// Import every part of every session; the state must equal the donor's
// whole range byte for byte.
bool run_all_parts(lab const& l, options const& o, all_parts const& parts,
    std::vector<session_part> const& wholes)
{
    llama_context* ctx =
        make_context(l, static_cast<int>(l.sessions.size()));
    bool ok = true;
    {
        engine eng(session_engine_options(l, ctx));
        hpx::future<void> done = hpx::async([&] { eng.run(); });
        for (std::size_t s = 0; s != l.sessions.size(); ++s)
        {
            std::string const& name = l.sessions[s].name;
            eng.begin_import(name, parts[s].front().header).get();
            for (session_part const& p : parts[s])
                eng.import_part(name, p).get();
            session_part const now =
                eng.export_range(name, 0, parts[s].back().header.to).get();
            bool const equal = same_part(now, wholes[s]);
            ok = ok && equal;
            std::printf("ALLPARTS run=%d session=%s parts=%zu tokens=%u "
                        "equal_state=%d\n",
                o.run, name.c_str(), parts[s].size(), parts[s].back().header.to,
                equal ? 1 : 0);
        }
        ok = finish(eng, done) && ok;
    }
    llama_free(ctx);
    return ok;
}

session_part resealed(session_part p, std::function<void(session_part&)> const& change)
{
    change(p);
    session_part_seal(p);
    return p;
}

// Parts that must be refused, each leaving its session as it was.
bool run_refusals(lab const& l, options const& o, all_parts const& p)
{
    if (l.sessions.size() < 4 || p[0].size() < 3)
        fail("the refusal checks need 4 sessions of at least 3 turns");
    std::string const a = l.sessions[0].name;
    std::string const b = l.sessions[1].name;
    std::string const c = l.sessions[2].name;
    std::string const d = l.sessions[3].name;

    llama_context* ctx =
        make_context(l, static_cast<int>(l.sessions.size()));
    bool ok = true;
    {
        engine eng(session_engine_options(l, ctx));
        hpx::future<void> done = hpx::async([&] { eng.run(); });
        auto importing = [&](std::string const& name, session_part const& q) {
            return [&eng, name, q] { eng.import_part(name, q).get(); };
        };

        // A missing part, then the session recovers with the right ones.
        eng.begin_import(a, p[0][0].header).get();
        eng.import_part(a, p[0][0]).get();
        ok = refusal(o, "missing_part", eng, a, importing(a, p[0][2])) && ok;
        eng.import_part(a, p[0][1]).get();
        eng.import_part(a, p[0][2]).get();
        bool const recovered =
            same_part(eng.export_range(a, 0, p[0][2].header.to).get(),
                session_parts_merge({p[0][0], p[0][1], p[0][2]}));
        std::printf("RECOVER run=%d check=missing_part equal_state=%d\n", o.run,
            recovered ? 1 : 0);
        ok = ok && recovered;

        // Parts out of order: the first part must start at 0.
        eng.begin_import(b, p[1][0].header).get();
        ok = refusal(o, "out_of_order", eng, b, importing(b, p[1][1])) && ok;

        // A part of another session.
        eng.begin_import(c, p[2][0].header).get();
        ok = refusal(o, "other_session", eng, c, importing(c, p[3][0])) && ok;

        // Damaged parts.
        session_part flipped = p[2][0];
        flipped.payload[flipped.payload.size() / 2] ^= 0x01;
        ok = refusal(o, "corrupt_payload", eng, c, importing(c, flipped)) && ok;
        session_part shorter = p[2][0];
        shorter.payload.pop_back();
        ok = refusal(o, "short_payload", eng, c, importing(c, shorter)) && ok;
        ok = refusal(o, "truncated_bytes", eng, c,
                 [&] {
                     std::vector<uint8_t> bytes = session_part_to_bytes(p[2][0]);
                     bytes.resize(bytes.size() - 100);
                     eng.import_part(c,
                            session_part_from_bytes(bytes.data(), bytes.size()))
                         .get();
                 }) &&
            ok;

        // An unknown format version, after a good first part.
        eng.import_part(c, p[2][0]).get();
        ok = refusal(o, "unknown_version", eng, c,
                 importing(c, resealed(p[2][1], [](session_part& q) {
                     q.header.format_version = 2;
                 }))) &&
            ok;
        // The same part twice: an overlap.
        ok = refusal(o, "overlap", eng, c, importing(c, p[2][0])) && ok;

        // Another model.
        ok = refusal(o, "other_model", eng, d,
                 [&] {
                     session_part const q = resealed(p[3][0],
                         [](session_part& r) { r.header.model_id ^= 1; });
                     eng.begin_import(d, q.header).get();
                 }) &&
            ok;

        // One call with a missing part loads nothing and leaves no import.
        ok = refusal(o, "oneshot_missing_part", eng, d,
                 [&] { eng.import_parts(d, {p[3][0], p[3][2]}).get(); }) &&
            ok;
        ok = refusal(o, "no_import_begun", eng, d, importing(d, p[3][0])) && ok;

        // begin_import for a session that is already here.
        ok = refusal(o, "begin_existing", eng, a,
                 [&] { eng.begin_import(a, p[0][0].header).get(); }) &&
            ok;

        ok = finish(eng, done) && ok;
    }
    llama_free(ctx);
    std::printf("REFUSALS run=%d ok=%d\n", o.run, ok ? 1 : 0);
    return ok;
}

int run_spare(lab const& l, options const& o)
{
    std::vector<std::vector<tokens>> const ref =
        read_reference(o.dir, l.sessions);
    std::size_t const turns = l.sessions[0].turns.size();
    all_parts parts(l.sessions.size());
    std::vector<session_part> wholes;
    for (std::size_t s = 0; s != l.sessions.size(); ++s)
    {
        for (std::size_t t = 0; t != turns; ++t)
            parts[s].push_back(read_part(part_path(o, l.sessions[s], t)));
        wholes.push_back(read_part(whole_path(o, l.sessions[s])));
    }

    bool ok = true;
    for (std::size_t cut = 0; cut + 1 != turns; ++cut)
    {
        for (bool oneshot : {false, true})
            ok = run_case(l, o, ref, parts, oneshot, cut) && ok;
    }
    ok = run_all_parts(l, o, parts, wholes) && ok;
    ok = run_refusals(l, o, parts) && ok;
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
            fail("ranges need sessions of at least two turns");
        int const rc = o.role == "donor" ? run_donor(l, o) : run_spare(l, o);
        std::fflush(stdout);
        close_lab(l);
        return rc;
    });
}
