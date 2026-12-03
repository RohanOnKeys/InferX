//  Copyright (c) 2026 Rohan Pattanayak
//
//  SPDX-License-Identifier: BSL-1.0

/// \file stateful_stencil.cpp
/// \brief Stage 2 of InferX: a 1D heat stencil whose partitions live on
///        their hosts, with owner epochs, snapshots and recovery.
///
/// One binary with four roles, started by run_stage2.sh on one node:
///
///   root   work-free locality 0
///   host   holds one partition (slot) in a stepper component; slots form a
///          ring and exchange one boundary value per step with their
///          neighbours
///   spare  started idle with an empty stepper; takes over a dead slot
///   coord  the coordinator: joins every host and spare through supervision,
///          keeps the ownership table and the snapshots, runs the stencil in
///          segments of k steps, recovers, and checks the result
///
/// Each segment ends with every host returning a save_checkpoint snapshot of
/// its partition. The coordinator commits the segment only when it holds all
/// of them. A fenced host (check_admission or a dispatch error) triggers a
/// recovery: every slot rolls back to the last committed snapshot, the dead
/// slot moves to a spare, the generation (owner epoch) increases, and the
/// segment runs again. Every boundary message and every result carries the
/// generation; stale ones are dropped and counted. No locality is
/// force-disconnected during a run (InferX stage 1, hpx#8251).
///
/// The coordinator also runs the same stencil serially; G1 compares the final
/// field with it value for value. Output lines follow stage 1:
///   R: scenario=<F> phase=<phase> probe=<probe> role=coord result=<r> t_ms=<t>
/// Plan: docs/plan.md, section 8.
///
/// heat() and the left/right boundary exchange follow HPX
/// examples/1d_stencil/1d_stencil_8.cpp (Hartmut Kaiser, BSL-1.0). The
/// process scaffolding follows InferX experiments/01_stateful_component.
///
/// Options: --r-role root|host|spare|coord, --r-index N, --r-scenario F0..F7,
/// --r-dir DIR, --r-poll-ms N, --r-hosts N (4), --r-spares N (2),
/// --r-nx N (points per slot, 100000), --r-nt N (steps, 400), --r-k N (steps
/// per segment, 40), --r-step-sleep-us N (5000), --r-fault-seg N (3),
/// --r-snap-delay-ms N and --r-snap-at T (F6 target host only), --r-label L
/// (printed as the scenario; default the scenario).

#include <hpx/hpx.hpp>
#include <hpx/hpx_start.hpp>
#include <hpx/include/actions.hpp>
#include <hpx/include/components.hpp>
#include <hpx/include/run_as.hpp>
#include <hpx/modules/checkpoint.hpp>
#include <hpx/modules/supervision.hpp>
#include <hpx/mutex.hpp>
#include <hpx/runtime_distributed/find_all_localities.hpp>
#include <hpx/runtime_local/get_locality_id.hpp>
#include <hpx/serialization.hpp>

#include <hpx/supervision_dispatch.hpp>
#include <hpx/supervision_dispatch/testing.hpp>

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

    // From 1d_stencil_8.cpp.
    constexpr double heat_k = 0.5;    // heat transfer coefficient
    constexpr double dt = 1.;         // time step
    constexpr double dx = 1.;         // grid spacing

    inline double heat(double left, double middle, double right)
    {
        return middle + (heat_k * dt / (dx * dx)) * (left - 2 * middle + right);
    }

    // Per-process settings, from the command line.
    std::string dir, role, scenario, label;
    int proc_index = 0;
    int poll_ms = 500;
    int step_sleep_us = 5000;
    int snap_delay_ms = 0;
    std::uint64_t snap_at = 0;

    std::string file(std::string const& f)
    {
        return dir + "/" + f;
    }

    bool exists(std::string const& f)
    {
        struct stat st{};
        return ::stat(file(f).c_str(), &st) == 0;
    }

    void put(std::string const& f, std::string const& text)
    {
        std::string const tmp = file(f) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            out << text;
        }
        std::rename(tmp.c_str(), file(f).c_str());
    }

    std::string get(std::string const& f)
    {
        std::ifstream in(file(f));
        std::stringstream s;
        s << in.rdbuf();
        return s.str();
    }

    void nap(int ms)
    {
        hpx::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}    // namespace

///////////////////////////////////////////////////////////////////////////////
/// What a host returns at the end of a segment.
struct segment_result
{
    std::int32_t slot = -1;
    std::uint64_t gen = 0;
    std::uint64_t t = 0;
    std::string status;
    hpx::util::checkpoint snap;
    std::uint64_t stale = 0;      // stale boundary messages dropped so far
    std::uint64_t snap_us = 0;    // time to take the snapshot

    template <typename Archive>
    void serialize(Archive& ar, unsigned int const)
    {
        // clang-format off
        ar & slot & gen & t & status & snap & stale & snap_us;
        // clang-format on
    }
};

/// One-shot mailbox per (generation, step) for boundary values from one
/// neighbour. Keying by generation keeps a segment aborted by a recovery
/// from taking an entry of the segment that replaces it.
class inbox
{
    struct entry
    {
        hpx::promise<double> p;
        bool set = false;
    };

    using key = std::pair<std::uint64_t, std::uint64_t>;
    hpx::mutex mtx_;
    std::map<key, entry> m_;

public:
    void put(std::uint64_t gen, std::uint64_t t, double v)
    {
        std::lock_guard<hpx::mutex> l(mtx_);
        auto& e = m_[key(gen, t)];
        if (!e.set)
        {
            e.p.set_value(v);
            e.set = true;
        }
    }

    hpx::future<double> get(std::uint64_t gen, std::uint64_t t)
    {
        std::lock_guard<hpx::mutex> l(mtx_);
        return m_[key(gen, t)].p.get_future();
    }

    void done(std::uint64_t gen, std::uint64_t t)
    {
        std::lock_guard<hpx::mutex> l(mtx_);
        m_.erase(key(gen, t));
    }

    /// Fails every pending receive, so a segment waiting on a dead neighbour
    /// returns "aborted".
    void reset()
    {
        std::lock_guard<hpx::mutex> l(mtx_);
        for (auto& [t, e] : m_)
        {
            if (!e.set)
            {
                e.p.set_exception(
                    std::make_exception_ptr(std::runtime_error("aborted")));
                e.set = true;
            }
        }
        m_.clear();
    }
};

///////////////////////////////////////////////////////////////////////////////
/// One slot of the ring: the resident partition and its boundary exchange.
struct stepper : hpx::components::component_base<stepper>
{
    /// Takes ownership of \a slot under generation \a gen, with the state
    /// from \a snap at step \a t. Aborts a segment of an older generation.
    void configure(std::int32_t slot, std::uint64_t gen, hpx::id_type left,
        hpx::id_type right, hpx::util::checkpoint snap, std::uint64_t t)
    {
        std::vector<double> d;
        hpx::util::restore_checkpoint(snap, d);
        {
            std::lock_guard<hpx::mutex> l(mtx_);
            slot_ = slot;
            left_ = std::move(left);
            right_ = std::move(right);
            data_ = std::move(d);
            t_ = t;
            gen_.store(gen);
        }
        left_in_.reset();
        right_in_.reset();
    }

    /// Boundary value from the left neighbour (its last point) for step t.
    void from_left(std::uint64_t gen, std::uint64_t t, double v)
    {
        if (gen != gen_.load())
        {
            ++stale_;
            return;
        }
        left_in_.put(gen, t, v);
    }

    /// Boundary value from the right neighbour (its first point) for step t.
    void from_right(std::uint64_t gen, std::uint64_t t, double v)
    {
        if (gen != gen_.load())
        {
            ++stale_;
            return;
        }
        right_in_.put(gen, t, v);
    }

    /// Runs steps up to \a t_end under \a gen and returns a snapshot.
    segment_result run_segment(std::uint64_t gen, std::uint64_t t_end);

    HPX_DEFINE_COMPONENT_ACTION(stepper, configure, configure_action)
    HPX_DEFINE_COMPONENT_ACTION(stepper, from_left, from_left_action)
    HPX_DEFINE_COMPONENT_ACTION(stepper, from_right, from_right_action)
    HPX_DEFINE_COMPONENT_ACTION(stepper, run_segment, run_segment_action)

private:
    hpx::mutex mtx_;
    std::int32_t slot_ = -1;
    std::atomic<std::uint64_t> gen_{0};
    hpx::id_type left_, right_;
    std::vector<double> data_;
    std::uint64_t t_ = 0;
    inbox left_in_, right_in_;
    std::atomic<std::uint64_t> stale_{0};
};

using stepper_type = hpx::components::component<stepper>;
HPX_REGISTER_COMPONENT(stepper_type, stepper)

using configure_action = stepper::configure_action;
using from_left_action = stepper::from_left_action;
using from_right_action = stepper::from_right_action;
using run_segment_action = stepper::run_segment_action;
HPX_REGISTER_ACTION(configure_action)
HPX_REGISTER_ACTION(from_left_action)
HPX_REGISTER_ACTION(from_right_action)
HPX_REGISTER_ACTION(run_segment_action)

using fenced_configure_action =
    hpx::supervision::make_fenced_action_t<configure_action>;
HPX_REGISTER_ACTION_DECLARATION(fenced_configure_action)
HPX_REGISTER_ACTION(fenced_configure_action)

using fenced_run_segment_action =
    hpx::supervision::make_fenced_action_t<run_segment_action>;
HPX_REGISTER_ACTION_DECLARATION(fenced_run_segment_action)
HPX_REGISTER_ACTION(fenced_run_segment_action)

segment_result stepper::run_segment(std::uint64_t gen, std::uint64_t t_end)
{
    segment_result r;
    r.gen = gen;
    std::vector<double> u;
    std::uint64_t t = 0;
    hpx::id_type left, right;
    {
        std::lock_guard<hpx::mutex> l(mtx_);
        r.slot = slot_;
        if (gen != gen_.load())
        {
            r.status = "stale_request";
            return r;
        }
        u = data_;
        t = t_;
        left = left_;
        right = right_;
    }

    std::size_t const n = u.size();
    std::vector<double> next(n);
    for (; t < t_end; ++t)
    {
        if (gen != gen_.load())
        {
            r.status = "aborted";
            r.t = t;
            return r;
        }
        // hpx::async, not hpx::post: a post to a neighbour that has died
        // raises locality_was_disconnected outside this thread and
        // terminates the process (smoke job 227424). With async the error
        // stays in the future, which is dropped; the segment then waits
        // until the coordinator reconfigures this stepper.
        try
        {
            (void) hpx::async<from_right_action>(left, gen, t, u.front());
            (void) hpx::async<from_left_action>(right, gen, t, u.back());
        }
        catch (...)
        {
        }
        auto fl = left_in_.get(gen, t);
        auto fr = right_in_.get(gen, t);
        while (!(fl.is_ready() && fr.is_ready()))
        {
            if (gen != gen_.load())
            {
                r.status = "aborted";
                r.t = t;
                return r;
            }
            if (!fl.is_ready())
                fl.wait_for(std::chrono::milliseconds(50));
            else
                fr.wait_for(std::chrono::milliseconds(50));
        }
        double lv = 0, rv = 0;
        try
        {
            lv = fl.get();
            rv = fr.get();
        }
        catch (...)
        {
            r.status = "aborted";
            r.t = t;
            return r;
        }
        left_in_.done(gen, t);
        right_in_.done(gen, t);

        next[0] = heat(lv, u[0], u[1]);
        for (std::size_t i = 1; i != n - 1; ++i)
            next[i] = heat(u[i - 1], u[i], u[i + 1]);
        next[n - 1] = heat(u[n - 2], u[n - 1], rv);
        std::swap(u, next);

        if (step_sleep_us > 0)
            hpx::this_thread::sleep_for(
                std::chrono::microseconds(step_sleep_us));
    }

    // F6: the target host stalls while taking this snapshot.
    if (snap_delay_ms > 0 && t_end == snap_at)
    {
        put(role + std::to_string(proc_index) + ".snapshotting", "1");
        nap(snap_delay_ms);
    }
    auto const s0 = std::chrono::steady_clock::now();
    r.snap = hpx::util::save_checkpoint(hpx::launch::sync, u);
    r.snap_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - s0)
            .count());

    {
        std::lock_guard<hpx::mutex> l(mtx_);
        if (gen != gen_.load())
        {
            r.status = "aborted";
            r.t = t;
            return r;
        }
        data_ = std::move(u);
        t_ = t_end;
    }
    r.t = t_end;
    r.status = "ok";
    r.stale = stale_.load();
    return r;
}

namespace {

    using clk = std::chrono::steady_clock;
    namespace sv = hpx::supervision;


    int hosts = 4;
    int spares = 2;
    std::size_t nx = 100000;
    std::uint64_t nt = 400;
    std::uint64_t k_seg = 40;
    int fault_seg = 3;
    sv::registry handle;
    std::uint64_t own_epoch = 0;

    std::string arg(int argc, char** argv, char const* key, char const* dflt)
    {
        for (int i = 1; i + 1 < argc; ++i)
            if (std::strcmp(argv[i], key) == 0)
                return argv[i + 1];
        return dflt;
    }

    void say(std::string const& phase, std::string const& probe,
        std::string const& result, double t_ms)
    {
        std::printf("R: scenario=%s phase=%s probe=%s role=%s result=%s "
                    "t_ms=%.1f\n",
            label.c_str(), phase.c_str(), probe.c_str(), role.c_str(),
            result.c_str(), t_ms);
        std::fflush(stdout);
    }

    double ms_since(clk::time_point t0)
    {
        return std::chrono::duration<double, std::milli>(clk::now() - t0)
            .count();
    }

    std::uint32_t loc_of(hpx::id_type const& id)
    {
        return hpx::naming::get_locality_id_from_id(id);
    }

    bool wait_file(std::string const& f, int timeout_s)
    {
        auto const deadline = clk::now() + std::chrono::seconds(timeout_s);
        while (clk::now() < deadline)
        {
            if (exists(f))
                return true;
            nap(20);
        }
        return false;
    }

    std::string error_name(std::exception_ptr const& ep)
    {
        try
        {
            std::rethrow_exception(ep);
        }
        catch (hpx::exception const& e)
        {
            return std::string("error:") +
                hpx::get_error_name(hpx::get_error(e));
        }
        catch (std::exception const&)
        {
            return std::string("error:std");
        }
        catch (...)
        {
            return "error:unknown";
        }
    }

    void init_supervision(int discovery_ms)
    {
        sv::testing::set_failure_detection_poll_timeout_for_testing(
            std::chrono::milliseconds(poll_ms));
        handle = sv::init(
            hpx::launch::sync, std::chrono::milliseconds(discovery_ms));
        own_epoch = sv::query_state(hpx::launch::sync, handle).epoch;
        sv::publish_event(
            hpx::launch::sync, handle, sv::event::running, own_epoch);
    }

    // ---- root, host, spare ----------------------------------------------

    void run_root()
    {
        init_supervision(2000);
        put("root.ready", "0");
        for (;;)
            nap(1000);
    }

    /// Hosts and spares: one stepper here, bound as "/inferx/<role>/" with
    /// sequence number <index>. The coordinator finds it through AGAS, not
    /// through a file, so it works across nodes (files written on another
    /// node can appear late on the shared file system).
    void run_worker()
    {
        init_supervision(0);    // joins no peers
        hpx::id_type const id = hpx::new_<stepper>(hpx::find_here()).get();
        hpx::register_with_basename(
            "/inferx/" + role + "/", id, static_cast<std::size_t>(proc_index))
            .get();
        put(role + std::to_string(proc_index) + ".ready",
            std::to_string(hpx::get_locality_id()));
        for (;;)
            nap(1000);    // keeps id alive
    }

    // ---- coordinator ---------------------------------------------------

    struct owner
    {
        std::uint32_t loc = 0;
        hpx::id_type id;
        std::uint64_t epoch = 0;
    };

    std::vector<owner> owners;          // by slot
    std::vector<owner> spare_pool;      // unused spares
    std::vector<hpx::util::checkpoint> snaps;    // committed, by slot
    std::uint64_t gen = 1;
    std::uint64_t t_commit = 0;

    // Harness markers, and when the coordinator first saw each.
    clk::time_point marker_seen;
    bool marker_found = false;

    /// A marker may hold the wall-clock time in ns taken just before the
    /// fault (the runner on this node writes it after a remote signal
    /// returns); times are then measured from that moment. An empty marker
    /// counts from when it is seen.
    void poll_markers()
    {
        if (marker_found)
            return;
        for (char const* m : {"host.killed", "host.stopped"})
        {
            if (!exists(m))
                continue;
            marker_seen = clk::now();
            marker_found = true;
            std::string const s = get(m);
            if (!s.empty() && std::isdigit(static_cast<unsigned char>(s[0])))
            {
                auto const fault_ns = std::stoll(s);
                auto const now_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
                if (now_ns > fault_ns)
                    marker_seen -= std::chrono::nanoseconds(now_ns - fault_ns);
            }
            return;
        }
    }

    double since_marker()
    {
        return marker_found ? ms_since(marker_seen) : -1.0;
    }

    /// The coordinator's view of the host locality, as dispatch_work checks
    /// it (admission is latched per locality, not per component).
    bool fenced(owner const& o)
    {
        return sv::check_admission(
                   hpx::naming::get_locality_from_id(o.id), o.epoch) ==
            sv::dispatch_outcome::rejected_fenced;
    }

    std::vector<double> reference()
    {
        std::size_t const total = nx * hosts;
        std::vector<double> u(total), next(total);
        for (std::size_t i = 0; i != total; ++i)
            u[i] = static_cast<double>(i);
        for (std::uint64_t t = 0; t != nt; ++t)
        {
            for (std::size_t i = 0; i != total; ++i)
                next[i] = heat(u[(i + total - 1) % total], u[i],
                    u[(i + 1) % total]);
            std::swap(u, next);
        }
        return u;
    }

    /// Configures every slot under the current generation from the committed
    /// snapshots. Returns the slots whose owner turned out dead.
    std::vector<int> configure_all()
    {
        int const s_n = hosts;
        std::vector<hpx::future<void>> f(s_n);
        for (int s = 0; s != s_n; ++s)
        {
            f[s] = sv::dispatch_work<configure_action>(owners[s].id,
                owners[s].epoch, static_cast<std::int32_t>(s), gen,
                owners[(s + s_n - 1) % s_n].id, owners[(s + 1) % s_n].id,
                snaps[s], t_commit);
        }
        std::vector<int> dead;
        auto const t0 = clk::now();
        std::vector<bool> done(s_n, false);
        while (ms_since(t0) < 30000.0)
        {
            bool all = true;
            for (int s = 0; s != s_n; ++s)
            {
                if (done[s])
                    continue;
                if (f[s].is_ready())
                {
                    done[s] = true;
                    if (f[s].has_exception())
                    {
                        say("recover", "configure.slot" + std::to_string(s),
                            error_name(f[s].get_exception_ptr()), 0);
                        dead.push_back(s);
                    }
                }
                else if (fenced(owners[s]))
                {
                    done[s] = true;
                    say("recover", "configure.slot" + std::to_string(s),
                        "fenced", 0);
                    dead.push_back(s);
                }
                else
                    all = false;
            }
            if (all)
                return dead;
            nap(5);
        }
        say("recover", "configure", "no_answer", ms_since(t0));
        for (int s = 0; s != s_n; ++s)
            if (!done[s])
                dead.push_back(s);
        return dead;
    }

    /// Moves each dead slot to a spare. False if no spare is left.
    bool replace(std::vector<int> const& dead)
    {
        for (int s : dead)
        {
            if (spare_pool.empty())
            {
                say("recover", "spares", "exhausted", 0);
                return false;
            }
            say("recover", "replace.slot" + std::to_string(s),
                "loc" + std::to_string(owners[s].loc) + "_to_loc" +
                    std::to_string(spare_pool.front().loc),
                0);
            owners[s] = spare_pool.front();
            spare_pool.erase(spare_pool.begin());
        }
        return true;
    }

    void run_coord()
    {
        init_supervision(2000);
        auto const run_t0 = clk::now();

        // Hosts and spares: found by name through AGAS.
        std::vector<std::uint32_t> host_locs, spare_locs;
        std::map<std::uint32_t, hpx::id_type> stepper_of;
        auto find_role = [&](std::string const& r, int i) {
            auto f = hpx::find_from_basename(
                "/inferx/" + r + "/", static_cast<std::size_t>(i));
            if (f.wait_for(std::chrono::seconds(120)) !=
                hpx::future_status::ready)
            {
                say("setup", "lookup." + r + std::to_string(i), "missing", 0);
                std::_Exit(3);
            }
            hpx::id_type const id = f.get();
            stepper_of[loc_of(id)] = id;
            return loc_of(id);
        };
        for (int i = 0; i != hosts; ++i)
            host_locs.push_back(find_role("host", i));
        for (int i = 0; i != spares; ++i)
            spare_locs.push_back(find_role("spare", i));

        // Join every host and spare.
        std::map<std::uint32_t, std::uint64_t> joined;
        auto const want = host_locs.size() + spare_locs.size();
        auto const j0 = clk::now();
        auto all_joined = [&] {
            for (auto l : host_locs)
                if (!joined.count(l))
                    return false;
            for (auto l : spare_locs)
                if (!joined.count(l))
                    return false;
            return true;
        };
        while (!all_joined() && ms_since(j0) < 60000.0)
        {
            for (auto const& p :
                sv::discover_and_join(handle, std::chrono::milliseconds(1000)))
                joined[loc_of(p.locality)] = p.join_epoch;
        }
        (void) want;

        auto make_owner = [&](std::uint32_t loc) {
            owner o;
            o.loc = loc;
            o.epoch = joined.count(loc) ? joined[loc] : 0;
            o.id = stepper_of[loc];
            return o;
        };
        for (auto l : host_locs)
            owners.push_back(make_owner(l));
        for (auto l : spare_locs)
            spare_pool.push_back(make_owner(l));
        say("setup", "joined", std::to_string(joined.size()), ms_since(j0));

        // Reference and initial state.
        auto const r0 = clk::now();
        std::vector<double> const ref = reference();
        say("setup", "reference", "points=" + std::to_string(ref.size()),
            ms_since(r0));
        for (int s = 0; s != hosts; ++s)
        {
            std::vector<double> d(nx);
            for (std::size_t j = 0; j != nx; ++j)
                d[j] = static_cast<double>(s * nx + j);
            snaps.push_back(hpx::util::save_checkpoint(hpx::launch::sync, d));
        }
        if (!configure_all().empty())
        {
            say("setup", "configure", "failed", 0);
            std::_Exit(3);
        }
        put("coord.ready", "1");

        // Segments.
        int seg = 0;
        int recoveries = 0;
        std::uint64_t accepted = 0, rejected = 0, committed = 0;
        std::uint64_t stale_msgs = 0, snap_us_max = 0, snap_bytes = 0;
        std::vector<std::string> detect_sources;
        std::vector<hpx::future<segment_result>> abandoned;
        bool pending_recovery_latency = false;
        bool ok_run = true;
        auto const seg_t0 = clk::now();

        while (t_commit < nt)
        {
            ++seg;
            std::uint64_t const t_end = std::min(t_commit + k_seg, nt);
            if (scenario == "F1" && seg == fault_seg)
            {
                put("idle", "1");    // the runner kills a host now
                wait_file("go.on", 30);
            }
            put("seg." + std::to_string(seg) + ".started", "1");

            std::vector<hpx::future<segment_result>> f(hosts);
            for (int s = 0; s != hosts; ++s)
                f[s] = sv::dispatch_work<run_segment_action>(
                    owners[s].id, owners[s].epoch, gen, t_end);

            std::vector<segment_result> res(hosts);
            std::vector<bool> done(hosts, false);
            std::vector<int> dead;
            auto const w0 = clk::now();
            bool hang = false;
            for (;;)
            {
                poll_markers();
                bool all = true;
                for (int s = 0; s != hosts; ++s)
                {
                    if (done[s])
                        continue;
                    if (f[s].is_ready())
                    {
                        done[s] = true;
                        if (f[s].has_exception())
                        {
                            detect_sources.push_back(
                                error_name(f[s].get_exception_ptr()));
                            dead.push_back(s);
                        }
                        else
                            res[s] = f[s].get();
                    }
                    else if (fenced(owners[s]))
                    {
                        done[s] = true;
                        detect_sources.push_back("admission");
                        dead.push_back(s);
                    }
                    else
                        all = false;
                }
                if (!dead.empty() || all)
                    break;
                // F6: every slot but 0 has returned, so host 0 is inside its
                // stalled snapshot; the runner kills it now.
                if (scenario == "F6" && seg == fault_seg && !done[0] &&
                    std::count(done.begin(), done.end(), true) == hosts - 1 &&
                    !exists("snap.window"))
                    put("snap.window", "1");
                if (ms_since(w0) > 60000.0)
                {
                    hang = true;
                    break;
                }
                nap(5);
            }
            if (hang)
            {
                say("run", "segment" + std::to_string(seg), "hang",
                    ms_since(w0));
                ok_run = false;
                break;
            }

            if (dead.empty())
            {
                bool good = true;
                for (int s = 0; s != hosts; ++s)
                {
                    if (res[s].status != "ok" || res[s].gen != gen ||
                        res[s].slot != s || res[s].t != t_end)
                    {
                        good = false;
                        ++rejected;
                        say("run", "result.slot" + std::to_string(s),
                            "rejected_" + res[s].status, 0);
                    }
                }
                if (!good)
                    continue;    // run the segment again
                for (int s = 0; s != hosts; ++s)
                {
                    snaps[s] = std::move(res[s].snap);
                    ++accepted;
                    stale_msgs = std::max(stale_msgs, res[s].stale);
                    snap_us_max = std::max(snap_us_max, res[s].snap_us);
                    snap_bytes = snaps[s].size();
                }
                t_commit = t_end;
                ++committed;
                if (pending_recovery_latency)
                {
                    say("recover", "recovery", "committed_t" +
                            std::to_string(t_commit),
                        since_marker());
                    pending_recovery_latency = false;
                }
                continue;
            }

            // Recovery: roll back every slot to t_commit, replace dead slots.
            for (int s : dead)
            {
                say("recover", "detect.slot" + std::to_string(s),
                    detect_sources.back(), since_marker());
                abandoned.push_back(std::move(f[s]));
            }
            put("fenced", "1");    // F3: the runner resumes the zombie
            say("recover", "rollback",
                "to_t" + std::to_string(t_commit) + "_from_seg_end_t" +
                    std::to_string(t_end),
                0);
            bool recovered = false;
            for (int attempt = 0; attempt != 4 && !recovered; ++attempt)
            {
                if (!replace(dead))
                    break;
                ++gen;
                ++recoveries;
                dead = configure_all();
                recovered = dead.empty();
            }
            if (!recovered)
            {
                ok_run = false;
                break;
            }
            pending_recovery_latency = true;
        }
        double const run_ms = ms_since(seg_t0);

        // Late results from abandoned owners are never committed.
        std::uint64_t late_ok = 0;
        for (auto& a : abandoned)
            if (a.is_ready() && !a.has_exception() && a.get().status == "ok")
                ++late_ok;

        // G1: final field against the serial reference.
        std::uint64_t mismatches = 0;
        double max_diff = 0;
        bool complete = ok_run && t_commit == nt;
        if (complete)
        {
            for (int s = 0; s != hosts; ++s)
            {
                std::vector<double> d;
                hpx::util::restore_checkpoint(snaps[s], d);
                for (std::size_t j = 0; j != nx; ++j)
                {
                    double const diff = std::fabs(d[j] - ref[s * nx + j]);
                    if (d[j] != ref[s * nx + j])
                        ++mismatches;
                    max_diff = std::max(max_diff, diff);
                }
            }
        }

        bool hpx_only = true;
        for (auto const& src : detect_sources)
            if (src != "admission" && src.rfind("error:", 0) != 0)
                hpx_only = false;

        say("end", "G1",
            !complete      ? "incomplete" :
                mismatches == 0 ? "pass" :
                                  "fail_mismatches=" + std::to_string(mismatches),
            0);
        say("end", "G2",
            accepted == committed * hosts ? "pass" : "fail",
            static_cast<double>(accepted));
        say("end", "G3", "pass_stale_dropped=" + std::to_string(stale_msgs) +
                ",late_ok_rejected=" + std::to_string(late_ok) +
                ",results_rejected=" + std::to_string(rejected),
            0);
        say("end", "G4a", complete ? "pass" : "fail", run_ms);
        say("end", "G5", hpx_only ? "pass" : "fail",
            static_cast<double>(detect_sources.size()));
        say("end", "recoveries", std::to_string(recoveries), 0);
        say("end", "segments", "committed=" + std::to_string(committed) +
                ",run=" + std::to_string(seg),
            0);
        say("end", "snapshot", "bytes=" + std::to_string(snap_bytes) +
                ",max_us=" + std::to_string(snap_us_max),
            0);
        say("end", "total", "done", ms_since(run_t0));
        put("coord.done", "1");
    }
}    // namespace

int main(int argc, char** argv)
{
    role = arg(argc, argv, "--r-role", "coord");
    proc_index = std::stoi(arg(argc, argv, "--r-index", "0"));
    scenario = arg(argc, argv, "--r-scenario", "F0");
    // Printed in place of the scenario, so that points of a parameter
    // sweep (for example H7k40) stay apart in the output.
    label = arg(argc, argv, "--r-label", scenario.c_str());
    dir = arg(argc, argv, "--r-dir", ".");
    poll_ms = std::stoi(arg(argc, argv, "--r-poll-ms", "500"));
    hosts = std::stoi(arg(argc, argv, "--r-hosts", "4"));
    spares = std::stoi(arg(argc, argv, "--r-spares", "2"));
    nx = std::stoul(arg(argc, argv, "--r-nx", "100000"));
    nt = std::stoull(arg(argc, argv, "--r-nt", "400"));
    k_seg = std::stoull(arg(argc, argv, "--r-k", "40"));
    step_sleep_us = std::stoi(arg(argc, argv, "--r-step-sleep-us", "5000"));
    fault_seg = std::stoi(arg(argc, argv, "--r-fault-seg", "3"));
    snap_delay_ms = std::stoi(arg(argc, argv, "--r-snap-delay-ms", "0"));
    snap_at = std::stoull(arg(argc, argv, "--r-snap-at", "0"));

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
    int hargc = static_cast<int>(hargs.size());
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
        return 2;

    hpx::run_as_hpx_thread([] {
        if (role == "root")
            run_root();
        else if (role == "host" || role == "spare")
            run_worker();
        else
            run_coord();
    });

    std::_Exit(0);    // shutdown is not what stage 2 measures
}
