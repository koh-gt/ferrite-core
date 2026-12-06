// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test/util/fext_corpus.h>

#include <random.h>
#include <uint256.h>
#include <util/string.h>

namespace fext {
namespace test {

std::vector<std::string> MakeMessageCorpus(size_t count, uint64_t seed)
{
    static const char* const WORDS[] = {
        "hello", "world", "ferrite", "chat", "block", "miner", "price", "moon", "gm", "fext", "test", "node", "wallet",
        "today", "news",
        "\xe4\xbd\xa0\xe5\xa5\xbd",                                                     // Chinese
        "\xe4\xb8\x96\xe7\x95\x8c",                                                     // Chinese
        "\xe3\x81\x93\xe3\x82\x93\xe3\x81\xab\xe3\x81\xa1\xe3\x81\xaf",                 // Japanese
        "\xec\x95\x88\xeb\x85\x95\xed\x95\x98\xec\x84\xb8\xec\x9a\x94",                 // Korean
        "\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4\xe0\xa5\x87",     // Hindi
        "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7",                                     // Arabic
        "\xd0\xbf\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82",                             // Russian
        "\xf0\x9f\x9a\x80",                                                             // an emoji
        "\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd",                                             // an emoji with a skin tone
    };
    uint256 key;
    for (int i = 0; i < 8; ++i) *(key.begin() + i) = static_cast<unsigned char>(seed >> (8 * i));
    FastRandomContext rng(key);
    std::vector<std::string> corpus;
    corpus.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        std::string message;
        if (rng.randrange(100) < 3) {
            message = "{\"p\":\"fec-20\",\"op\":\"mint\",\"tick\":\"FEXT\",\"amt\":\"" + ToString(rng.randrange(10000)) + "\"}";
        } else {
            const size_t length = rng.randrange(100) < 90 ? 10 + rng.randrange(71) : 81 + rng.randrange(1000);
            while (message.size() < length) {
                const uint64_t kind = rng.randrange(100);
                if (kind < 2) {
                    message += "https://example.org/p/" + ToString(rng.randrange(100000));
                } else if (kind < 3) {
                    message += ToString(rng.randrange(256)) + "." + ToString(rng.randrange(256)) + ".1." + ToString(rng.randrange(256));
                } else if (kind < 4) {
                    message += "#tag" + ToString(rng.randrange(50));
                } else if (kind < 5) {
                    message += "fec1qxy2kgdygjrsqtzq2n0yrf2493p83kkfjhx0wlh";
                } else {
                    message += WORDS[rng.randrange(sizeof(WORDS) / sizeof(WORDS[0]))];
                }
                message += ' ';
            }
        }
        corpus.push_back(std::move(message));
    }
    return corpus;
}

} // namespace test
} // namespace fext
