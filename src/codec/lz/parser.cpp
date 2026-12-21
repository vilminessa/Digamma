#include "digamma/codec/detail/lz/parser.hpp"

#include <optional>

namespace digamma::codec::lz {

std::vector<Token> parse(std::span<const std::byte> data, MatchFinderParams params, uint32_t max_window) {
    const uint32_t n = static_cast<uint32_t>(data.size());
    MatchFinder finder(data, params, max_window);

    std::vector<Token> tokens;
    tokens.reserve(data.size() / 8 + 16);
    uint32_t pos = 0;
    uint32_t lit = 0;
    while (pos < n) {
        finder.insert_upto(pos);
        std::optional<Match> match = finder.find_best(pos);

        uint32_t budget = params.lazy;
        while (match && match->length < params.nice_len && budget > 0 && pos + 1 < n) {
            --budget;
            finder.insert_upto(pos + 1);
            const std::optional<Match> next = finder.find_best(pos + 1);
            if (next && next->length > match->length) {
                ++pos;
                match = next;
            } else {
                break;
            }
        }

        if (match) {
            tokens.push_back(Token{Token::Kind::kLiteralRun, lit, pos - lit, 0});
            tokens.push_back(Token{Token::Kind::kMatch, pos, match->length, match->distance});
            pos += match->length;
            lit = pos;
        } else {
            ++pos;
        }
    }
    if (lit < n) {
        tokens.push_back(Token{Token::Kind::kLiteralRun, lit, n - lit, 0});
    }
    return tokens;
}

}  // namespace digamma::codec::lz
