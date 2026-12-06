// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_TEST_UTIL_FEXT_CORPUS_H
#define BITCOIN_TEST_UTIL_FEXT_CORPUS_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fext {
namespace test {

/**
 * A corpus of made-up OP_RETURN messages for the matcher's tests and benchmark, in UTF-8, the same for the same
 * count and seed. It mixes the kinds of text a message board carries: 90 % of the messages have 10 to 80 bytes and
 * the rest up to 1,080; they are words of English, Chinese, Japanese, Korean, Hindi, Arabic and Russian and emoji,
 * with a web link in 2 % of the words, an IPv4 address, a tag and a Ferrite address in 1 % each, and 3 % of the
 * messages are JSON inscriptions ({"p":"fec-20",...}). A million messages have about 100 MB.
 */
std::vector<std::string> MakeMessageCorpus(size_t count, uint64_t seed);

} // namespace test
} // namespace fext

#endif // BITCOIN_TEST_UTIL_FEXT_CORPUS_H
