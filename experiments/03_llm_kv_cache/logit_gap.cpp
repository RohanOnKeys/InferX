// How close the choice was where a run differs from the reference: the logit
// gap between the two tokens, after a prefill of everything before them.
//
//   logit_gap --ref DIR --points FILE --model GGUF --sessions FILE
//             [--threads N]
//
// Each line of the points file is the first difference of a session:
// <session> <turn> <index> <token>. Up to there the session equals the
// reference in DIR, so these four identify the prefix. Token -1 means that the
// run ended the turn; the likeliest end-of-generation token stands for it.

#include "session_common.hpp"

#include <map>

namespace {

struct choice
{
    llama_token token;
    float logit;
};

choice look_up(lab const& l, std::vector<float> const& logits, int token)
{
    if (token >= 0)
        return {token, logits.at(static_cast<std::size_t>(token))};
    choice best{-1, 0};
    for (llama_token k = 0; k != l.n_vocab(); ++k)
    {
        float const v = logits[static_cast<std::size_t>(k)];
        if (llama_vocab_is_eog(l.vocab(), k) &&
            (best.token < 0 || v > best.logit))
        {
            best = {k, v};
        }
    }
    if (best.token < 0)
        fail("the model has no end-of-generation token");
    return best;
}

int run(lab const& l, std::string const& ref_dir, std::string const& points)
{
    std::vector<std::vector<tokens>> const ref =
        read_reference(ref_dir, l.sessions);
    std::ifstream in(points);
    if (!in)
        fail("cannot read " + points);
    std::string name;
    std::size_t turn = 0, index = 0;
    int got = 0;
    while (in >> name >> turn >> index >> got)
    {
        std::size_t s = 0;
        while (s != l.sessions.size() && l.sessions[s].name != name)
            ++s;
        if (s == l.sessions.size() || turn >= ref[s].size() ||
            index > ref[s][turn].size())
        {
            fail("bad point in " + points + ": " + name);
        }
        tokens prefix;
        for (std::size_t t = 0; t <= turn; ++t)
        {
            tokens const& p = l.sessions[s].turns[t];
            tokens const& g = ref[s][t];
            prefix.insert(prefix.end(), p.begin(), p.end());
            prefix.insert(prefix.end(), g.begin(),
                t == turn ? g.begin() + static_cast<std::ptrdiff_t>(index) :
                            g.end());
        }
        int const want = index < ref[s][turn].size() ? ref[s][turn][index] : -1;
        std::vector<float> const logits = logits_after(l, std::move(prefix));
        choice const a = look_up(l, logits, want);
        choice const b = look_up(l, logits, got);
        std::printf("GAP session=%s turn=%zu index=%zu ref=%d got=%d "
                    "gap=%.5f top=%.5f\n",
            name.c_str(), turn, index, want, got, a.logit - b.logit,
            *std::max_element(logits.begin(), logits.end()));
        std::fflush(stdout);
    }
    if (!in.eof())
        fail("bad line in " + points);
    return 0;
}

}    // namespace

int main(int argc, char** argv)
{
    std::map<std::string, std::string> o{{"--threads", "8"}};
    for (int i = 1; i + 1 < argc; i += 2)
        o[argv[i]] = argv[i + 1];
    for (char const* key : {"--ref", "--points", "--model", "--sessions"})
    {
        if (o[key].empty())
            fail(std::string(key) + " is required");
    }
    return with_hpx([&] {
        lab l = open_lab(o["--model"], o["--sessions"],
            std::atoi(o["--threads"].c_str()));
        int const rc = run(l, o["--ref"], o["--points"]);
        close_lab(l);
        return rc;
    });
}
