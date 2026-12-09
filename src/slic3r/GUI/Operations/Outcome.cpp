#include "Outcome.hpp"

#include "slic3r/GUI/I18N.hpp"

#include <boost/format.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Ops {

namespace {

std::string filled(const std::string& text, const std::vector<std::string>& args)
{
    if (args.empty())
        return text;
    boost::format fmt(text);
    fmt.exceptions(boost::io::no_error_bits);
    for (const std::string& arg : args)
        fmt % arg;
    return fmt.str();
}

std::string lower_ascii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::size_t edit_distance(const std::string& a, const std::string& b)
{
    std::vector<std::size_t> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j)
        row[j] = j;
    for (std::size_t i = 1; i <= a.size(); ++i) {
        std::size_t diagonal = row[0];
        row[0]               = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t above = row[j];
            row[j]                  = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diagonal                = above;
        }
    }
    return row[b.size()];
}

std::vector<std::string> split_words(const std::string& s)
{
    std::vector<std::string> words;
    std::string              cur;
    for (unsigned char c : lower_ascii(s)) {
        if (std::isalnum(c)) {
            cur.push_back(char(c));
        } else if (!cur.empty()) {
            words.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty())
        words.push_back(std::move(cur));
    return words;
}

} // namespace

wxString Refusal::translated() const
{
    return wxString::FromUTF8(filled(I18N::translate_utf8(msgid), args).c_str());
}

std::string Refusal::english() const
{
    return filled(msgid, args);
}

std::vector<std::string> closest_names(std::vector<std::string> candidates, const std::string& name)
{
    const std::string              needle = lower_ascii(name);
    const std::vector<std::string> words  = split_words(name);

    std::vector<std::tuple<int, std::size_t, std::string>> ranked;
    ranked.reserve(candidates.size());
    for (std::string& cand : candidates) {
        const std::string lc   = lower_ascii(cand);
        int               hits = 0;
        for (const std::string& w : words) {
            if (lc.find(w) != std::string::npos)
                ++hits;
        }
        const std::size_t dist = edit_distance(needle, lc);
        ranked.emplace_back(-hits, dist, std::move(cand));
    }

    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (std::get<0>(a) != std::get<0>(b))
            return std::get<0>(a) < std::get<0>(b);
        return std::get<1>(a) < std::get<1>(b);
    });

    std::vector<std::string> out;
    const std::size_t        limit = std::min<std::size_t>(ranked.size(), 8);
    out.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i)
        out.push_back(std::move(std::get<2>(ranked[i])));
    return out;
}

}}} // namespace Slic3r::GUI::Ops
