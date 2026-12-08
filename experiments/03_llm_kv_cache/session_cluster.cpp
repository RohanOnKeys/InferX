// Stage 3, step 4 (C5): engines on separate HPX localities, with a coordinator
// that delivers every session's tokens to the client once and in order.
//
// One binary with four roles, started by run_c5.sh:
//
//   root    work-free locality 0
//   engine  one llama-hpx engine; holds the sessions the coordinator gives it
//   spare   the same, started idle; stores snapshots and takes sessions over
//   coord   owns the session table: session -> (engine, owner epoch, delivered
//           tokens); sends each turn to the session's owner
//
// Token path: the owner sends every token to the coordinator as it is
// produced, with (session, owner epoch, index), and waits for the answer
// before it sends the next one. The coordinator delivers a token only if it
// comes from the current owner epoch and has the next index; anything else is
// dropped and counted. An owner whose token is refused cancels the request.
//
// Cases, all without a failure:
//
//   stay      every session stays on its engine, no snapshots
//   snapshot  after every turn but the last, the engine sends the session's KV
//             state to a spare
//   move      as snapshot; after the first turn every session moves to the
//             spare that stores it, under a new owner epoch. At the end the
//             old owners are asked to run a turn under the old epoch: none of
//             their tokens may be delivered.
//
// The reference is the uninterrupted run written by session_handover --role
// donor. Process setup and supervision follow experiments/02_stateful_stencil.
//
// Options: --r-role root|engine|spare|coord, --r-index N, --r-dir DIR,
// --r-case stay|snapshot|move, --r-run N, --r-engines N, --r-spares N,
// --r-cpus LIST (cores of this process: first one per HPX worker, the rest for
// llama.cpp), --r-model GGUF, --r-sessions FILE, --r-ref DIR, --r-max-new N.

#include "session_common.hpp"

#include <hpx/include/actions.hpp>
#include <hpx/include/components.hpp>
#include <hpx/include/run_as.hpp>
#include <hpx/modules/supervision.hpp>
#include <hpx/mutex.hpp>
#include <hpx/runtime_local/get_locality_id.hpp>
#include <hpx/runtime_local/get_os_thread_count.hpp>
#include <hpx/serialization.hpp>

#include <hpx/supervision_dispatch.hpp>
#include <hpx/supervision_dispatch/testing.hpp>

#include <dirent.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace {

    using clk = std::chrono::steady_clock;
    namespace sv = hpx::supervision;

    double ms_since(clk::time_point t0)
    {
        return std::chrono::duration<double, std::milli>(clk::now() - t0)
            .count();
    }

    // Per-process settings, from the command line.
    std::string role, dir, test_case;
    int proc_index = 0;
    int run_index = 0;
    int n_engines = 2;
    int n_spares = 2;
    int max_new = 64;

    // Engine and spare: the engine of this process.
    engine* the_engine = nullptr;

    // Coordinator: what it knows about one session.
    struct session_state
    {
        hpx::mutex mtx;
        std::uint64_t epoch = 1;    // current owner epoch
        tokens delivered;           // to the client, over all turns
        std::uint64_t stale = 0;        // dropped: old owner epoch
        std::uint64_t misplaced = 0;    // dropped: not the next index
    };
    std::map<std::string, std::unique_ptr<session_state>> table;
}    // namespace

///////////////////////////////////////////////////////////////////////////////
// Messages

struct turn_result
{
    std::string status;    // ok, stale (a token was refused) or failed
    std::uint64_t produced = 0;
    bool reused = false;    // the session's KV cache was resident

    template <typename Archive>
    void serialize(Archive& ar, unsigned int const)
    {
        // clang-format off
        ar & status & produced & reused;
        // clang-format on
    }
};

struct stored_session
{
    std::string name;
    std::uint64_t epoch = 0;    // owner epoch that took the snapshot
    std::int32_t turn = -1;     // last finished turn in it
    std::vector<std::int32_t> history;
    std::vector<std::uint8_t> kv;

    template <typename Archive>
    void serialize(Archive& ar, unsigned int const)
    {
        // clang-format off
        ar & name & epoch & turn & history & kv;
        // clang-format on
    }
};

struct save_result
{
    bool stored = false;
    std::uint64_t bytes = 0;
    double export_ms = 0;
    double send_ms = 0;    // until the store has confirmed

    template <typename Archive>
    void serialize(Archive& ar, unsigned int const)
    {
        // clang-format off
        ar & stored & bytes & export_ms & send_ms;
        // clang-format on
    }
};

struct take_over_result
{
    std::int32_t turn = -1;
    std::uint64_t history = 0;    // tokens in the imported KV state
    double import_ms = 0;

    template <typename Archive>
    void serialize(Archive& ar, unsigned int const)
    {
        // clang-format off
        ar & turn & history & import_ms;
        // clang-format on
    }
};

///////////////////////////////////////////////////////////////////////////////
// Coordinator side of the token path

struct mailbox : hpx::components::component_base<mailbox>
{
    // One token from an engine. True if it was delivered to the client.
    bool deliver(std::string name, std::uint64_t epoch,
        std::uint64_t index, std::int32_t token)
    {
        session_state& s = *table.at(name);
        std::lock_guard<hpx::mutex> l(s.mtx);
        if (epoch != s.epoch)
        {
            ++s.stale;
            return false;
        }
        if (index != s.delivered.size())
        {
            ++s.misplaced;
            return false;
        }
        s.delivered.push_back(token);
        return true;
    }

    HPX_DEFINE_COMPONENT_ACTION(mailbox, deliver, deliver_action)
};

using mailbox_type = hpx::components::component<mailbox>;
HPX_REGISTER_COMPONENT(mailbox_type, mailbox)
using deliver_action = mailbox::deliver_action;
HPX_REGISTER_ACTION(deliver_action)

///////////////////////////////////////////////////////////////////////////////
// Engine side

// The action arguments are taken by value, as dispatch_work wraps them.
struct engine_host : hpx::components::component_base<engine_host>
{
    // Run one turn and send its tokens to box, the first with first_index.
    turn_result run_turn(std::string name, std::uint64_t epoch,
        std::uint64_t first_index, std::vector<std::int32_t> prompt,
        std::int32_t budget, hpx::id_type box);

    // Export the session and store it on another engine process.
    save_result save_session(std::string name, std::uint64_t epoch,
        std::int32_t turn, hpx::id_type store);

    // Keep a snapshot for another engine. False if it comes from an owner
    // epoch older than one seen before.
    bool keep(stored_session s);

    // Import the stored snapshot into this engine, under a new owner epoch.
    take_over_result take_over(std::string name, std::uint64_t epoch);

    HPX_DEFINE_COMPONENT_ACTION(engine_host, run_turn, run_turn_action)
    HPX_DEFINE_COMPONENT_ACTION(engine_host, save_session, save_session_action)
    HPX_DEFINE_COMPONENT_ACTION(engine_host, keep, keep_action)
    HPX_DEFINE_COMPONENT_ACTION(engine_host, take_over, take_over_action)

private:
    std::atomic<std::int32_t> next_request_{0};
    hpx::mutex mtx_;
    std::map<std::string, stored_session> store_;
    std::map<std::string, std::uint64_t> newest_epoch_;
};

using engine_host_type = hpx::components::component<engine_host>;
HPX_REGISTER_COMPONENT(engine_host_type, engine_host)

using run_turn_action = engine_host::run_turn_action;
using save_session_action = engine_host::save_session_action;
using keep_action = engine_host::keep_action;
using take_over_action = engine_host::take_over_action;
HPX_REGISTER_ACTION(run_turn_action)
HPX_REGISTER_ACTION(save_session_action)
HPX_REGISTER_ACTION(keep_action)
HPX_REGISTER_ACTION(take_over_action)

using fenced_run_turn_action =
    hpx::supervision::make_fenced_action_t<run_turn_action>;
HPX_REGISTER_ACTION_DECLARATION(fenced_run_turn_action)
HPX_REGISTER_ACTION(fenced_run_turn_action)

using fenced_save_session_action =
    hpx::supervision::make_fenced_action_t<save_session_action>;
HPX_REGISTER_ACTION_DECLARATION(fenced_save_session_action)
HPX_REGISTER_ACTION(fenced_save_session_action)

using fenced_take_over_action =
    hpx::supervision::make_fenced_action_t<take_over_action>;
HPX_REGISTER_ACTION_DECLARATION(fenced_take_over_action)
HPX_REGISTER_ACTION(fenced_take_over_action)

turn_result engine_host::run_turn(std::string name, std::uint64_t epoch,
    std::uint64_t first_index, std::vector<std::int32_t> prompt,
    std::int32_t budget, hpx::id_type box)
{
    submit_request q;
    q.request_id = ++next_request_;
    q.prompt_tokens = std::move(prompt);
    q.decode_budget = budget;
    q.session_id = name;
    q.want_stream = true;
    submit_handle h = the_engine->submit_request(std::move(q));

    turn_result r;
    bool current = true;
    for (;;)
    {
        token_stream_event const ev = h.stream->get(hpx::launch::sync);
        if (ev.kind == stream_event_kind::closed)
            break;
        if (!current)
            continue;    // until the cancelled request closes its stream
        // hpx::async, not hpx::post: see the note in stage 2. Waiting for the
        // answer keeps the tokens in order.
        current = hpx::async<deliver_action>(
            box, name, epoch, first_index + r.produced, ev.token_id)
                      .get();
        if (current)
            ++r.produced;
        else
            h.cancel(*the_engine);
    }

    request_result const done = h.result.get();
    r.reused = done.admission_src == admission_source::session_reuse;
    if (!current)
        r.status = "stale";
    else
        r.status =
            done.status == request_status::completed ? "ok" : "failed";
    return r;
}

save_result engine_host::save_session(std::string name, std::uint64_t epoch,
    std::int32_t turn, hpx::id_type store)
{
    save_result r;
    auto const t0 = clk::now();
    session_snapshot snap = the_engine->export_session(name).get();
    r.export_ms = ms_since(t0);
    r.bytes = snap.kv.size();

    stored_session s;
    s.name = name;
    s.epoch = epoch;
    s.turn = turn;
    s.history = std::move(snap.tokens);
    s.kv = std::move(snap.kv);
    auto const t1 = clk::now();
    r.stored = hpx::async<keep_action>(store, std::move(s)).get();
    r.send_ms = ms_since(t1);
    return r;
}

bool engine_host::keep(stored_session s)
{
    std::lock_guard<hpx::mutex> l(mtx_);
    std::uint64_t& newest = newest_epoch_[s.name];
    if (s.epoch < newest)
        return false;
    newest = s.epoch;
    std::string const name = s.name;
    store_[name] = std::move(s);
    return true;
}

take_over_result engine_host::take_over(std::string name, std::uint64_t epoch)
{
    session_snapshot snap;
    take_over_result r;
    {
        std::lock_guard<hpx::mutex> l(mtx_);
        auto const it = store_.find(name);
        if (it == store_.end())
            throw std::runtime_error("take_over: no snapshot of " + name);
        newest_epoch_[name] = epoch;
        snap.session_id = name;
        snap.tokens = std::move(it->second.history);
        snap.kv = std::move(it->second.kv);
        r.turn = it->second.turn;
        store_.erase(it);
    }
    r.history = snap.tokens.size();
    auto const t0 = clk::now();
    the_engine->import_session(std::move(snap)).get();
    r.import_ms = ms_since(t0);
    return r;
}

///////////////////////////////////////////////////////////////////////////////

namespace {

    sv::registry handle;

    std::string arg(int argc, char** argv, char const* key, char const* dflt)
    {
        for (int i = 1; i + 1 < argc; ++i)
            if (std::strcmp(argv[i], key) == 0)
                return argv[i + 1];
        return dflt;
    }

    void nap(int ms)
    {
        hpx::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }

    // Ready markers for the runner, which is on the same node.
    void put(std::string const& name)
    {
        std::string const path = dir + "/" + name;
        {
            std::ofstream out(path + ".tmp", std::ios::trunc);
            out << "1";
        }
        std::rename((path + ".tmp").c_str(), path.c_str());
    }

    // Let every thread this process has now run on cpus. HPX pins its workers
    // to the first cores of the machine in every process, also with
    // --hpx:bind=none, so processes on one node would share them.
    void confine_threads(std::vector<int> const& cpus)
    {
        cpu_set_t set;
        CPU_ZERO(&set);
        for (int c : cpus)
            CPU_SET(c, &set);
        DIR* const d = ::opendir("/proc/self/task");
        if (d == nullptr)
            fail("cannot list the threads of this process");
        while (dirent const* const e = ::readdir(d))
        {
            int const tid = std::atoi(e->d_name);
            // A thread may have ended since it was listed.
            if (tid > 0 && sched_setaffinity(tid, sizeof(set), &set) != 0 &&
                errno != ESRCH)
            {
                fail("sched_setaffinity failed");
            }
        }
        ::closedir(d);
    }

    void init_supervision(int discovery_ms)
    {
        sv::testing::set_failure_detection_poll_timeout_for_testing(
            std::chrono::milliseconds(500));
        handle = sv::init(
            hpx::launch::sync, std::chrono::milliseconds(discovery_ms));
        std::uint64_t const own_epoch =
            sv::query_state(hpx::launch::sync, handle).epoch;
        sv::publish_event(
            hpx::launch::sync, handle, sv::event::running, own_epoch);
    }

    void run_root()
    {
        init_supervision(2000);
        put("root.ready");
        for (;;)
            nap(1000);
    }

    void run_engine()
    {
        hpx::future<void> const running =
            hpx::async([] { the_engine->run(); });
        init_supervision(0);    // joins no peers
        hpx::id_type const id = hpx::new_<engine_host>(hpx::find_here()).get();
        hpx::register_with_basename("/inferx/" + role + "/", id,
            static_cast<std::size_t>(proc_index))
            .get();
        put(role + std::to_string(proc_index) + ".ready");
        while (!running.is_ready())    // keeps id alive
            nap(200);
        fail("the engine stopped: " + the_engine->result().error);
    }

    // ---- coordinator ---------------------------------------------------

    struct host
    {
        std::string name;    // engine0, spare1, ...
        hpx::id_type id;
        std::uint64_t join_epoch = 0;
    };
    std::vector<host> engines, spares;

    std::vector<session> sessions;
    std::vector<std::vector<tokens>> reference;
    hpx::id_type box;
    std::atomic<int> problems{0};

    void problem(std::string const& what)
    {
        ++problems;
        std::printf("PROBLEM case=%s run=%d %s\n", test_case.c_str(), run_index,
            what.c_str());
        std::fflush(stdout);
    }

    // Wait for an answer from h. False on an error, a fence or a timeout; a
    // call to a locality that dies never completes, so the fence is polled.
    template <typename T>
    bool answer(
        hpx::future<T> f, host const& h, std::string const& what, T& out)
    {
        auto const t0 = clk::now();
        while (f.wait_for(std::chrono::milliseconds(20)) !=
            hpx::future_status::ready)
        {
            if (sv::check_admission(hpx::naming::get_locality_from_id(h.id),
                    h.join_epoch) == sv::dispatch_outcome::rejected_fenced)
            {
                problem(what + " on " + h.name + ": fenced");
                return false;
            }
            if (ms_since(t0) > 120000.0)
            {
                problem(what + " on " + h.name + ": no answer");
                return false;
            }
        }
        try
        {
            out = f.get();
            return true;
        }
        catch (std::exception const& e)
        {
            problem(what + " on " + h.name + ": " + e.what());
            return false;
        }
    }

    // What one session saw; printed at the end of the run.
    struct session_report
    {
        bool equal = false;
        int reused = 0;
        bool old_owner_refused = true;
    };

    // Play one session to the end; runs as an HPX task.
    session_report play(std::size_t s)
    {
        session const& se = sessions[s];
        session_state& st = *table.at(se.name);
        bool const snapshots = test_case != "stay";
        bool const move = test_case == "move";

        // Sessions are spread over the engines; a session's snapshots go to
        // the spare that would take it over.
        host const* owner = &engines[s % engines.size()];
        std::size_t store = (s % engines.size()) % spares.size();

        session_report r;
        tokens history;
        std::uint64_t epoch = 1;
        for (std::size_t t = 0; t != se.turns.size(); ++t)
        {
            history.insert(
                history.end(), se.turns[t].begin(), se.turns[t].end());
            std::uint64_t first = 0;
            {
                std::lock_guard<hpx::mutex> l(st.mtx);
                first = st.delivered.size();
            }
            auto const t0 = clk::now();
            turn_result tr;
            if (!answer(sv::dispatch_work<run_turn_action>(owner->id,
                            owner->join_epoch, se.name, epoch, first, history,
                            static_cast<std::int32_t>(max_new), box),
                    *owner, se.name + " turn " + std::to_string(t), tr))
            {
                return r;
            }
            double const turn_ms = ms_since(t0);
            tokens got;
            {
                std::lock_guard<hpx::mutex> l(st.mtx);
                got.assign(st.delivered.begin() +
                        static_cast<std::ptrdiff_t>(first),
                    st.delivered.end());
            }
            if (tr.status != "ok" || tr.produced != got.size())
            {
                problem(se.name + " turn " + std::to_string(t) + ": status " +
                    tr.status + ", produced " + std::to_string(tr.produced) +
                    ", delivered " + std::to_string(got.size()));
                return r;
            }
            r.reused += tr.reused ? 1 : 0;
            history.insert(history.end(), got.begin(), got.end());
            std::printf("TURN case=%s run=%d session=%s turn=%zu host=%s "
                        "epoch=%llu tokens=%zu reused=%d ms=%.1f\n",
                test_case.c_str(), run_index, se.name.c_str(), t,
                owner->name.c_str(), static_cast<unsigned long long>(epoch),
                got.size(), tr.reused ? 1 : 0, turn_ms);

            if (got != reference[s][t])
            {
                std::size_t i = 0;
                while (i < got.size() && i < reference[s][t].size() &&
                    got[i] == reference[s][t][i])
                {
                    ++i;
                }
                std::printf("DIFF case=%s run=%d session=%s turn=%zu "
                            "index=%zu ref=%d got=%d\n",
                    test_case.c_str(), run_index, se.name.c_str(), t, i,
                    i < reference[s][t].size() ? reference[s][t][i] : -1,
                    i < got.size() ? got[i] : -1);
                return r;
            }

            if (!snapshots || t + 1 == se.turns.size())
                continue;
            save_result sr;
            if (!answer(sv::dispatch_work<save_session_action>(owner->id,
                            owner->join_epoch, se.name, epoch,
                            static_cast<std::int32_t>(t), spares[store].id),
                    *owner, se.name + " snapshot", sr))
            {
                return r;
            }
            if (!sr.stored)
                problem(se.name + " snapshot refused");
            std::printf("SAVE case=%s run=%d session=%s turn=%zu to=%s "
                        "bytes=%llu export_ms=%.2f send_ms=%.2f\n",
                test_case.c_str(), run_index, se.name.c_str(), t,
                spares[store].name.c_str(),
                static_cast<unsigned long long>(sr.bytes), sr.export_ms,
                sr.send_ms);

            if (!move || t != 0)
                continue;
            {
                std::lock_guard<hpx::mutex> l(st.mtx);
                epoch = ++st.epoch;
            }
            owner = &spares[store];
            store = (store + 1) % spares.size();
            auto const m0 = clk::now();
            take_over_result to;
            if (!answer(sv::dispatch_work<take_over_action>(
                            owner->id, owner->join_epoch, se.name, epoch),
                    *owner, se.name + " take over", to))
            {
                return r;
            }
            std::printf("MOVE case=%s run=%d session=%s to=%s epoch=%llu "
                        "history=%llu import_ms=%.2f ms=%.2f\n",
                test_case.c_str(), run_index, se.name.c_str(),
                owner->name.c_str(), static_cast<unsigned long long>(epoch),
                static_cast<unsigned long long>(to.history), to.import_ms,
                ms_since(m0));
        }
        std::fflush(stdout);
        r.equal = true;
        return r;
    }

    // Ask the session's first owner to run the second turn again under the old
    // epoch. True if it was refused and nothing reached the client.
    bool old_owner_refused(std::size_t s)
    {
        session const& se = sessions[s];
        session_state& st = *table.at(se.name);
        host const& old = engines[s % engines.size()];
        tokens prompt = se.turns[0];
        prompt.insert(
            prompt.end(), reference[s][0].begin(), reference[s][0].end());
        prompt.insert(prompt.end(), se.turns[1].begin(), se.turns[1].end());

        std::size_t before = 0;
        {
            std::lock_guard<hpx::mutex> l(st.mtx);
            before = st.delivered.size();
        }
        turn_result tr;
        if (!answer(sv::dispatch_work<run_turn_action>(old.id, old.join_epoch,
                        se.name, std::uint64_t(1),
                        static_cast<std::uint64_t>(reference[s][0].size()),
                        prompt, static_cast<std::int32_t>(max_new), box),
                old, se.name + " old owner", tr))
        {
            return false;
        }
        std::lock_guard<hpx::mutex> l(st.mtx);
        return tr.status == "stale" && tr.produced == 0 && st.stale == 1 &&
            st.delivered.size() == before;
    }

    void find_and_join()
    {
        auto find = [](std::string const& r, int n, std::vector<host>& out) {
            for (int i = 0; i != n; ++i)
            {
                auto f = hpx::find_from_basename(
                    "/inferx/" + r + "/", static_cast<std::size_t>(i));
                if (f.wait_for(std::chrono::seconds(120)) !=
                    hpx::future_status::ready)
                {
                    fail("no " + r + " " + std::to_string(i));
                }
                out.push_back(host{r + std::to_string(i), f.get(), 0});
            }
        };
        find("engine", n_engines, engines);
        find("spare", n_spares, spares);

        std::map<std::uint32_t, std::uint64_t> joined;
        auto const t0 = clk::now();
        for (;;)
        {
            bool all = true;
            for (auto* list : {&engines, &spares})
            {
                for (host& h : *list)
                {
                    auto const it =
                        joined.find(hpx::naming::get_locality_id_from_id(h.id));
                    if (it == joined.end())
                        all = false;
                    else
                        h.join_epoch = it->second;
                }
            }
            if (all)
                return;
            if (ms_since(t0) > 60000.0)
                fail("not every engine and spare joined");
            for (auto const& p :
                sv::discover_and_join(handle, std::chrono::milliseconds(1000)))
            {
                joined[hpx::naming::get_locality_id_from_id(p.locality)] =
                    p.join_epoch;
            }
        }
    }

    int run_coord()
    {
        init_supervision(2000);
        find_and_join();
        box = hpx::new_<mailbox>(hpx::find_here()).get();
        for (auto const& s : sessions)
            table[s.name] = std::make_unique<session_state>();

        auto const t0 = clk::now();
        std::vector<hpx::future<session_report>> f;
        for (std::size_t s = 0; s != sessions.size(); ++s)
            f.push_back(hpx::async([s] { return play(s); }));
        std::vector<session_report> reports;
        for (auto& x : f)
            reports.push_back(x.get());
        double const ms = ms_since(t0);

        // Before the old owners are asked: nothing may have been dropped.
        std::uint64_t stale = 0, misplaced = 0, delivered = 0, expected = 0;
        for (std::size_t s = 0; s != sessions.size(); ++s)
        {
            session_state& st = *table.at(sessions[s].name);
            std::lock_guard<hpx::mutex> l(st.mtx);
            stale += st.stale;
            misplaced += st.misplaced;
            delivered += st.delivered.size();
            for (auto const& g : reference[s])
                expected += g.size();
        }

        std::size_t equal = 0, refused = 0;
        int reused = 0;
        for (auto const& r : reports)
        {
            equal += r.equal ? 1 : 0;
            reused += r.reused;
        }
        bool const probe = test_case == "move" && equal == sessions.size();
        if (probe)
        {
            for (std::size_t s = 0; s != sessions.size(); ++s)
                refused += old_owner_refused(s) ? 1 : 0;
        }

        // Every turn after the first must find its KV cache, also after a move.
        int const want_reused =
            static_cast<int>(sessions.size() * (sessions[0].turns.size() - 1));
        bool const ok = problems == 0 && equal == sessions.size() &&
            delivered == expected && stale == 0 && misplaced == 0 &&
            reused == want_reused &&
            (test_case != "move" || refused == sessions.size());
        std::printf("CASE case=%s run=%d ok=%d equal=%zu/%zu delivered=%llu/%llu "
                    "stale=%llu misplaced=%llu reused=%d/%d old_refused=%s "
                    "problems=%d ms=%.0f tokens_per_s=%.1f\n",
            test_case.c_str(), run_index, ok ? 1 : 0, equal, sessions.size(),
            static_cast<unsigned long long>(delivered),
            static_cast<unsigned long long>(expected),
            static_cast<unsigned long long>(stale),
            static_cast<unsigned long long>(misplaced), reused, want_reused,
            probe ? (std::to_string(refused) + "/" +
                        std::to_string(sessions.size()))
                        .c_str() :
                    "-",
            problems.load(), ms, 1000.0 * static_cast<double>(delivered) / ms);
        std::fflush(stdout);
        return ok ? 0 : 1;
    }
}    // namespace

int main(int argc, char** argv)
{
    role = arg(argc, argv, "--r-role", "coord");
    proc_index = std::atoi(arg(argc, argv, "--r-index", "0").c_str());
    dir = arg(argc, argv, "--r-dir", ".");
    test_case = arg(argc, argv, "--r-case", "stay");
    run_index = std::atoi(arg(argc, argv, "--r-run", "0").c_str());
    n_engines = std::atoi(arg(argc, argv, "--r-engines", "2").c_str());
    n_spares = std::atoi(arg(argc, argv, "--r-spares", "2").c_str());
    max_new = std::atoi(arg(argc, argv, "--r-max-new", "64").c_str());
    std::string const model = arg(argc, argv, "--r-model", "");
    std::string const fixtures = arg(argc, argv, "--r-sessions", "");
    std::set<int> const cpu_set =
        parse_cpulist(arg(argc, argv, "--r-cpus", ""));
    std::vector<int> const cpus(cpu_set.begin(), cpu_set.end());
    bool const is_engine = role == "engine" || role == "spare";
    if (cpus.empty())
        fail("--r-cpus is required");
    if (test_case != "stay" && test_case != "snapshot" && test_case != "move")
        fail("unknown case " + test_case);
    if (n_engines < 1 || n_spares < 2)
        fail("need at least one engine and two spares");

    std::vector<char*> hargs{argv[0]};
    for (int i = 1; i < argc; ++i)
    {
        if (std::strncmp(argv[i], "--r-", 4) == 0)
        {
            ++i;
            continue;
        }
        hargs.push_back(argv[i]);
    }
    int const hargc = static_cast<int>(hargs.size());
    hargs.push_back(nullptr);

    hpx::init_params params;
    if (role == "root")
    {
        params.mode = hpx::runtime_mode::console;
        params.cfg = {"hpx.expect_connecting_localities!=1"};
    }
    else
    {
        params.mode = hpx::runtime_mode::connect;
    }
    if (!hpx::start(nullptr, hargc, hargs.data(), params))
        fail("hpx::start failed");

    // llama.cpp is set up here, on the main thread, because HPX tasks have
    // small stacks.
    // Not get_num_worker_threads(), which counts every connected locality.
    std::size_t const workers = hpx::get_os_thread_count();
    if (is_engine)
    {
        if (cpus.size() <= workers)
            fail("--r-cpus leaves no cores for llama.cpp");
        auto const split = cpus.begin() + static_cast<std::ptrdiff_t>(workers);
        std::vector<int> const hpx_cpus(cpus.begin(), split);
        std::vector<int> const pool_cpus(split, cpus.end());
        confine_threads(hpx_cpus);
        // The engine task is compute thread 0, on an HPX worker.
        static lab l = load_lab(model, fixtures,
            static_cast<int>(pool_cpus.size()) + 1, pool_cpus);
        the_engine = new engine(session_engine_options(
            l, make_context(l, static_cast<int>(l.sessions.size()))));
        std::printf("=== %s%d: hpx_workers=%zu compute_threads=%d cores=%s\n",
            role.c_str(), proc_index, workers, l.threads,
            arg(argc, argv, "--r-cpus", "").c_str());
        std::fflush(stdout);
    }
    else
    {
        confine_threads(cpus);
    }
    if (role == "coord")
    {
        // The coordinator only needs the vocabulary.
        llama_backend_init();
        llama_log_set([](ggml_log_level, char const*, void*) {}, nullptr);
        llama_model_params p = llama_model_default_params();
        p.vocab_only = true;
        llama_model* const m = llama_model_load_from_file(model.c_str(), p);
        if (m == nullptr)
            fail("cannot load the vocabulary of " + model);
        sessions = load_sessions(fixtures, llama_model_get_vocab(m));
        if (sessions[0].turns.size() < 2)
            fail("this test needs sessions of at least two turns");
        reference = read_reference(arg(argc, argv, "--r-ref", "."), sessions);
    }

    int rc = 0;
    hpx::run_as_hpx_thread([&] {
        try
        {
            if (role == "root")
                run_root();
            else if (is_engine)
                run_engine();
            else
                rc = run_coord();
        }
        catch (std::exception const& e)
        {
            fail(e.what());
        }
    });
    std::_Exit(rc);    // the runner ends the other processes
}
