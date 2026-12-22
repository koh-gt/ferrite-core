// Copyright (c) 2012-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <addrdb.h>
#include <addrman.h>
#include <chainparams.h>
#include <clientversion.h>
#include <cstdint>
#include <net.h>
#include <netbase.h>
#include <random.h>
#include <serialize.h>
#include <span.h>
#include <streams.h>
#include <test/util/setup_common.h>
#include <util/memory.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/system.h>
#include <version.h>

#include <boost/test/unit_test.hpp>

#include <ios>
#include <memory>
#include <string>

class CAddrManSerializationMock : public CAddrMan
{
public:
    virtual void Serialize(CDataStream& s) const = 0;

    //! Ensure that bucket placement is always the same for testing purposes.
    void MakeDeterministic()
    {
        nKey.SetNull();
        insecure_rand = FastRandomContext(true);
    }
};

class CAddrManUncorrupted : public CAddrManSerializationMock
{
public:
    void Serialize(CDataStream& s) const override
    {
        CAddrMan::Serialize(s);
    }
};

class CAddrManCorrupted : public CAddrManSerializationMock
{
public:
    void Serialize(CDataStream& s) const override
    {
        // Produces corrupt output that claims addrman has 20 addrs when it only has one addr.
        unsigned char nVersion = 1;
        s << nVersion;
        s << ((unsigned char)32);
        s << nKey;
        s << 10; // nNew
        s << 10; // nTried

        int nUBuckets = ADDRMAN_NEW_BUCKET_COUNT ^ (1 << 30);
        s << nUBuckets;

        CService serv;
        BOOST_CHECK(Lookup("252.1.1.1", serv, 7777, false));
        CAddress addr = CAddress(serv, NODE_NONE);
        CNetAddr resolved;
        BOOST_CHECK(LookupHost("252.2.2.2", resolved, false));
        CAddrInfo info = CAddrInfo(addr, resolved);
        s << info;
    }
};

static CDataStream AddrmanToStream(CAddrManSerializationMock& _addrman)
{
    CDataStream ssPeersIn(SER_DISK, CLIENT_VERSION);
    ssPeersIn << Params().MessageStart();
    ssPeersIn << _addrman;
    std::string str = ssPeersIn.str();
    std::vector<unsigned char> vchData(str.begin(), str.end());
    return CDataStream(vchData, SER_DISK, CLIENT_VERSION);
}

BOOST_FIXTURE_TEST_SUITE(net_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(cnode_listen_port)
{
    // test default
    uint16_t port = GetListenPort();
    BOOST_CHECK(port == Params().GetDefaultPort());
    // test set port
    uint16_t altPort = 12345;
    BOOST_CHECK(gArgs.SoftSetArg("-port", ToString(altPort)));
    port = GetListenPort();
    BOOST_CHECK(port == altPort);
}

BOOST_AUTO_TEST_CASE(caddrdb_read)
{
    // The address managers of this test and the next are on the heap: three
    // of them, 640 KiB each, would take nearly all of a 2 MiB stack, the
    // default for Windows programs built with MinGW, and do not fit in the
    // 1 MiB that MSVC gives by default.
    auto addrmanUncorrupted_ptr = MakeUnique<CAddrManUncorrupted>();
    CAddrManUncorrupted& addrmanUncorrupted = *addrmanUncorrupted_ptr;
    addrmanUncorrupted.MakeDeterministic();

    CService addr1, addr2, addr3;
    BOOST_CHECK(Lookup("250.7.1.1", addr1, 8333, false));
    BOOST_CHECK(Lookup("250.7.2.2", addr2, 9999, false));
    BOOST_CHECK(Lookup("250.7.3.3", addr3, 9999, false));
    BOOST_CHECK(Lookup(std::string("250.7.3.3", 9), addr3, 9999, false));
    BOOST_CHECK(!Lookup(std::string("250.7.3.3\0example.com", 21), addr3, 9999, false));

    // Add three addresses to new table.
    CService source;
    BOOST_CHECK(Lookup("252.5.1.1", source, 8333, false));
    BOOST_CHECK(addrmanUncorrupted.Add(CAddress(addr1, NODE_NONE), source));
    BOOST_CHECK(addrmanUncorrupted.Add(CAddress(addr2, NODE_NONE), source));
    BOOST_CHECK(addrmanUncorrupted.Add(CAddress(addr3, NODE_NONE), source));

    // Test that the de-serialization does not throw an exception.
    CDataStream ssPeers1 = AddrmanToStream(addrmanUncorrupted);
    bool exceptionThrown = false;
    auto addrman1_ptr = MakeUnique<CAddrMan>();
    CAddrMan& addrman1 = *addrman1_ptr;

    BOOST_CHECK(addrman1.size() == 0);
    try {
        unsigned char pchMsgTmp[4];
        ssPeers1 >> pchMsgTmp;
        ssPeers1 >> addrman1;
    } catch (const std::exception&) {
        exceptionThrown = true;
    }

    BOOST_CHECK(addrman1.size() == 3);
    BOOST_CHECK(exceptionThrown == false);

    // Test that CAddrDB::Read creates an addrman with the correct number of addrs.
    CDataStream ssPeers2 = AddrmanToStream(addrmanUncorrupted);

    auto addrman2_ptr = MakeUnique<CAddrMan>();
    CAddrMan& addrman2 = *addrman2_ptr;
    BOOST_CHECK(addrman2.size() == 0);
    BOOST_CHECK(CAddrDB::Read(addrman2, ssPeers2));
    BOOST_CHECK(addrman2.size() == 3);
}


BOOST_AUTO_TEST_CASE(caddrdb_read_corrupted)
{
    auto addrmanCorrupted_ptr = MakeUnique<CAddrManCorrupted>();
    CAddrManCorrupted& addrmanCorrupted = *addrmanCorrupted_ptr;
    addrmanCorrupted.MakeDeterministic();

    // Test that the de-serialization of corrupted addrman throws an exception.
    CDataStream ssPeers1 = AddrmanToStream(addrmanCorrupted);
    bool exceptionThrown = false;
    auto addrman1_ptr = MakeUnique<CAddrMan>();
    CAddrMan& addrman1 = *addrman1_ptr;
    BOOST_CHECK(addrman1.size() == 0);
    try {
        unsigned char pchMsgTmp[4];
        ssPeers1 >> pchMsgTmp;
        ssPeers1 >> addrman1;
    } catch (const std::exception&) {
        exceptionThrown = true;
    }
    // Even through de-serialization failed addrman is not left in a clean state.
    BOOST_CHECK(addrman1.size() == 1);
    BOOST_CHECK(exceptionThrown);

    // Test that CAddrDB::Read leaves addrman in a clean state if de-serialization fails.
    CDataStream ssPeers2 = AddrmanToStream(addrmanCorrupted);

    auto addrman2_ptr = MakeUnique<CAddrMan>();
    CAddrMan& addrman2 = *addrman2_ptr;
    BOOST_CHECK(addrman2.size() == 0);
    BOOST_CHECK(!CAddrDB::Read(addrman2, ssPeers2));
    BOOST_CHECK(addrman2.size() == 0);
}

BOOST_AUTO_TEST_CASE(cnode_simple_test)
{
    SOCKET hSocket = INVALID_SOCKET;
    NodeId id = 0;
    int height = 0;

    in_addr ipv4Addr;
    ipv4Addr.s_addr = 0xa0b0c001;

    CAddress addr = CAddress(CService(ipv4Addr, 7777), NODE_NETWORK);
    std::string pszDest;

    std::unique_ptr<CNode> pnode1 = MakeUnique<CNode>(
        id++, NODE_NETWORK, height, hSocket, addr,
        /* nKeyedNetGroupIn = */ 0,
        /* nLocalHostNonceIn = */ 0,
        CAddress(), pszDest, ConnectionType::OUTBOUND_FULL_RELAY);
    BOOST_CHECK(pnode1->IsFullOutboundConn() == true);
    BOOST_CHECK(pnode1->IsManualConn() == false);
    BOOST_CHECK(pnode1->IsBlockOnlyConn() == false);
    BOOST_CHECK(pnode1->IsFeelerConn() == false);
    BOOST_CHECK(pnode1->IsAddrFetchConn() == false);
    BOOST_CHECK(pnode1->IsInboundConn() == false);
    BOOST_CHECK_EQUAL(pnode1->ConnectedThroughNetwork(), Network::NET_IPV4);

    std::unique_ptr<CNode> pnode2 = MakeUnique<CNode>(
        id++, NODE_NETWORK, height, hSocket, addr,
        /* nKeyedNetGroupIn = */ 1,
        /* nLocalHostNonceIn = */ 1,
        CAddress(), pszDest, ConnectionType::INBOUND,
        /* inbound_onion = */ false);
    BOOST_CHECK(pnode2->IsFullOutboundConn() == false);
    BOOST_CHECK(pnode2->IsManualConn() == false);
    BOOST_CHECK(pnode2->IsBlockOnlyConn() == false);
    BOOST_CHECK(pnode2->IsFeelerConn() == false);
    BOOST_CHECK(pnode2->IsAddrFetchConn() == false);
    BOOST_CHECK(pnode2->IsInboundConn() == true);
    BOOST_CHECK_EQUAL(pnode2->ConnectedThroughNetwork(), Network::NET_IPV4);

    std::unique_ptr<CNode> pnode3 = MakeUnique<CNode>(
        id++, NODE_NETWORK, height, hSocket, addr,
        /* nKeyedNetGroupIn = */ 0,
        /* nLocalHostNonceIn = */ 0,
        CAddress(), pszDest, ConnectionType::OUTBOUND_FULL_RELAY,
        /* inbound_onion = */ true);
    BOOST_CHECK(pnode3->IsFullOutboundConn() == true);
    BOOST_CHECK(pnode3->IsManualConn() == false);
    BOOST_CHECK(pnode3->IsBlockOnlyConn() == false);
    BOOST_CHECK(pnode3->IsFeelerConn() == false);
    BOOST_CHECK(pnode3->IsAddrFetchConn() == false);
    BOOST_CHECK(pnode3->IsInboundConn() == false);
    BOOST_CHECK_EQUAL(pnode3->ConnectedThroughNetwork(), Network::NET_IPV4);

    std::unique_ptr<CNode> pnode4 = MakeUnique<CNode>(
        id++, NODE_NETWORK, height, hSocket, addr,
        /* nKeyedNetGroupIn = */ 1,
        /* nLocalHostNonceIn = */ 1,
        CAddress(), pszDest, ConnectionType::INBOUND,
        /* inbound_onion = */ true);
    BOOST_CHECK(pnode4->IsFullOutboundConn() == false);
    BOOST_CHECK(pnode4->IsManualConn() == false);
    BOOST_CHECK(pnode4->IsBlockOnlyConn() == false);
    BOOST_CHECK(pnode4->IsFeelerConn() == false);
    BOOST_CHECK(pnode4->IsAddrFetchConn() == false);
    BOOST_CHECK(pnode4->IsInboundConn() == true);
    BOOST_CHECK_EQUAL(pnode4->ConnectedThroughNetwork(), Network::NET_ONION);
}

BOOST_AUTO_TEST_CASE(cnetaddr_basic)
{
    CNetAddr addr;

    // IPv4, INADDR_ANY
    BOOST_REQUIRE(LookupHost("0.0.0.0", addr, false));
    BOOST_REQUIRE(!addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv4());

    BOOST_CHECK(addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "0.0.0.0");

    // IPv4, INADDR_NONE
    BOOST_REQUIRE(LookupHost("255.255.255.255", addr, false));
    BOOST_REQUIRE(!addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv4());

    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "255.255.255.255");

    // IPv4, casual
    BOOST_REQUIRE(LookupHost("12.34.56.78", addr, false));
    BOOST_REQUIRE(addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv4());

    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "12.34.56.78");

    // IPv6, in6addr_any
    BOOST_REQUIRE(LookupHost("::", addr, false));
    BOOST_REQUIRE(!addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv6());

    BOOST_CHECK(addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "::");

    // IPv6, casual
    BOOST_REQUIRE(LookupHost("1122:3344:5566:7788:9900:aabb:ccdd:eeff", addr, false));
    BOOST_REQUIRE(addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv6());

    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "1122:3344:5566:7788:9900:aabb:ccdd:eeff");

    // IPv6, scoped/link-local. See https://tools.ietf.org/html/rfc4007
    // We support non-negative decimal integers (uint32_t) as zone id indices.
    // Test with a fairly-high value, e.g. 32, to avoid locally reserved ids.
    const std::string link_local{"fe80::1"};
    const std::string scoped_addr{link_local + "%32"};
    BOOST_REQUIRE(LookupHost(scoped_addr, addr, false));
    BOOST_REQUIRE(addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv6());
    BOOST_CHECK(!addr.IsBindAny());
    const std::string addr_str{addr.ToString()};
    BOOST_CHECK(addr_str == scoped_addr || addr_str == "fe80:0:0:0:0:0:0:1");
    // The fallback case "fe80:0:0:0:0:0:0:1" is needed for macOS 10.14/10.15 and (probably) later.
    // Test that the delimiter "%" and default zone id of 0 can be omitted for the default scope.
    BOOST_REQUIRE(LookupHost(link_local + "%0", addr, false));
    BOOST_REQUIRE(addr.IsValid());
    BOOST_REQUIRE(addr.IsIPv6());
    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK_EQUAL(addr.ToString(), link_local);

    // TORv2
    BOOST_REQUIRE(addr.SetSpecial("6hzph5hv6337r6p2.onion"));
    BOOST_REQUIRE(addr.IsValid());
    BOOST_REQUIRE(addr.IsTor());

    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "6hzph5hv6337r6p2.onion");

    // TORv3
    const char* torv3_addr = "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion";
    BOOST_REQUIRE(addr.SetSpecial(torv3_addr));
    BOOST_REQUIRE(addr.IsValid());
    BOOST_REQUIRE(addr.IsTor());

    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK(!addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), torv3_addr);

    // TORv3, broken, with wrong checksum
    BOOST_CHECK(!addr.SetSpecial("pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscsad.onion"));

    // TORv3, broken, with wrong version
    BOOST_CHECK(!addr.SetSpecial("pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscrye.onion"));

    // TORv3, malicious
    BOOST_CHECK(!addr.SetSpecial(std::string{
        "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd\0wtf.onion", 66}));

    // TOR, bogus length
    BOOST_CHECK(!addr.SetSpecial(std::string{"mfrggzak.onion"}));

    // TOR, invalid base32
    BOOST_CHECK(!addr.SetSpecial(std::string{"mf*g zak.onion"}));

    // Internal
    addr.SetInternal("esffpp");
    BOOST_REQUIRE(!addr.IsValid()); // "internal" is considered invalid
    BOOST_REQUIRE(addr.IsInternal());

    BOOST_CHECK(!addr.IsBindAny());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "esffpvrt3wpeaygy.internal");

    // Totally bogus
    BOOST_CHECK(!addr.SetSpecial("totally bogus"));
}

BOOST_AUTO_TEST_CASE(cnetaddr_serialize_v1)
{
    CNetAddr addr;
    CDataStream s(SER_NETWORK, PROTOCOL_VERSION);

    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "00000000000000000000000000000000");
    s.clear();

    BOOST_REQUIRE(LookupHost("1.2.3.4", addr, false));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "00000000000000000000ffff01020304");
    s.clear();

    BOOST_REQUIRE(LookupHost("1a1b:2a2b:3a3b:4a4b:5a5b:6a6b:7a7b:8a8b", addr, false));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "1a1b2a2b3a3b4a4b5a5b6a6b7a7b8a8b");
    s.clear();

    BOOST_REQUIRE(addr.SetSpecial("6hzph5hv6337r6p2.onion"));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "fd87d87eeb43f1f2f3f4f5f6f7f8f9fa");
    s.clear();

    BOOST_REQUIRE(addr.SetSpecial("pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion"));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "00000000000000000000000000000000");
    s.clear();

    addr.SetInternal("a");
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "fd6ce9fe4549ca978112ca1bbdcafac2");
    s.clear();
}

BOOST_AUTO_TEST_CASE(cnetaddr_serialize_v2)
{
    CNetAddr addr;
    CDataStream s(SER_NETWORK, PROTOCOL_VERSION);
    // Add ADDRV2_FORMAT to the version so that the CNetAddr
    // serialize method produces an address in v2 format.
    s.SetVersion(s.GetVersion() | ADDRV2_FORMAT);

    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "021000000000000000000000000000000000");
    s.clear();

    BOOST_REQUIRE(LookupHost("1.2.3.4", addr, false));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "010401020304");
    s.clear();

    BOOST_REQUIRE(LookupHost("1a1b:2a2b:3a3b:4a4b:5a5b:6a6b:7a7b:8a8b", addr, false));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "02101a1b2a2b3a3b4a4b5a5b6a6b7a7b8a8b");
    s.clear();

    BOOST_REQUIRE(addr.SetSpecial("6hzph5hv6337r6p2.onion"));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "030af1f2f3f4f5f6f7f8f9fa");
    s.clear();

    BOOST_REQUIRE(addr.SetSpecial("kpgvmscirrdqpekbqjsvw5teanhatztpp2gl6eee4zkowvwfxwenqaid.onion"));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "042053cd5648488c4707914182655b7664034e09e66f7e8cbf1084e654eb56c5bd88");
    s.clear();

    BOOST_REQUIRE(addr.SetInternal("a"));
    s << addr;
    BOOST_CHECK_EQUAL(HexStr(s), "0210fd6ce9fe4549ca978112ca1bbdcafac2");
    s.clear();
}

BOOST_AUTO_TEST_CASE(cnetaddr_unserialize_v2)
{
    CNetAddr addr;
    CDataStream s(SER_NETWORK, PROTOCOL_VERSION);
    // Add ADDRV2_FORMAT to the version so that the CNetAddr
    // unserialize method expects an address in v2 format.
    s.SetVersion(s.GetVersion() | ADDRV2_FORMAT);

    // Valid IPv4.
    s << MakeSpan(ParseHex("01"          // network type (IPv4)
                           "04"          // address length
                           "01020304")); // address
    s >> addr;
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsIPv4());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "1.2.3.4");
    BOOST_REQUIRE(s.empty());

    // Invalid IPv4, valid length but address itself is shorter.
    s << MakeSpan(ParseHex("01"      // network type (IPv4)
                           "04"      // address length
                           "0102")); // address
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure, HasReason("end of data"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Invalid IPv4, with bogus length.
    s << MakeSpan(ParseHex("01"          // network type (IPv4)
                           "05"          // address length
                           "01020304")); // address
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("BIP155 IPv4 address with length 5 (should be 4)"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Invalid IPv4, with extreme length.
    s << MakeSpan(ParseHex("01"          // network type (IPv4)
                           "fd0102"      // address length (513 as CompactSize)
                           "01020304")); // address
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("Address too long: 513 > 512"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Valid IPv6.
    s << MakeSpan(ParseHex("02"                                  // network type (IPv6)
                           "10"                                  // address length
                           "0102030405060708090a0b0c0d0e0f10")); // address
    s >> addr;
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsIPv6());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "102:304:506:708:90a:b0c:d0e:f10");
    BOOST_REQUIRE(s.empty());

    // Valid IPv6, contains embedded "internal".
    s << MakeSpan(ParseHex(
        "02"                                  // network type (IPv6)
        "10"                                  // address length
        "fd6ce9fe4549ca978112ca1bbdcafac2")); // address: 0xfd + sha256("bitcoin")[0:5] +
                                              // sha256(name)[0:10]
    s >> addr;
    BOOST_CHECK(addr.IsInternal());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "zklycewkdo64v6wc.internal");
    BOOST_REQUIRE(s.empty());

    // Invalid IPv6, with bogus length.
    s << MakeSpan(ParseHex("02"    // network type (IPv6)
                           "04"    // address length
                           "00")); // address
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("BIP155 IPv6 address with length 4 (should be 16)"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Invalid IPv6, contains embedded IPv4.
    s << MakeSpan(ParseHex("02"                                  // network type (IPv6)
                           "10"                                  // address length
                           "00000000000000000000ffff01020304")); // address
    s >> addr;
    BOOST_CHECK(!addr.IsValid());
    BOOST_REQUIRE(s.empty());

    // Invalid IPv6, contains embedded TORv2.
    s << MakeSpan(ParseHex("02"                                  // network type (IPv6)
                           "10"                                  // address length
                           "fd87d87eeb430102030405060708090a")); // address
    s >> addr;
    BOOST_CHECK(!addr.IsValid());
    BOOST_REQUIRE(s.empty());

    // Valid TORv2.
    s << MakeSpan(ParseHex("03"                      // network type (TORv2)
                           "0a"                      // address length
                           "f1f2f3f4f5f6f7f8f9fa")); // address
    s >> addr;
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsTor());
    BOOST_CHECK(addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "6hzph5hv6337r6p2.onion");
    BOOST_REQUIRE(s.empty());

    // Invalid TORv2, with bogus length.
    s << MakeSpan(ParseHex("03"    // network type (TORv2)
                           "07"    // address length
                           "00")); // address
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("BIP155 TORv2 address with length 7 (should be 10)"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Valid TORv3.
    s << MakeSpan(ParseHex("04"                               // network type (TORv3)
                           "20"                               // address length
                           "79bcc625184b05194975c28b66b66b04" // address
                           "69f7f6556fb1ac3189a79b40dda32f1f"
                           ));
    s >> addr;
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsTor());
    BOOST_CHECK(!addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(),
                      "pg6mmjiyjmcrsslvykfwnntlaru7p5svn6y2ymmju6nubxndf4pscryd.onion");
    BOOST_REQUIRE(s.empty());

    // Invalid TORv3, with bogus length.
    s << MakeSpan(ParseHex("04" // network type (TORv3)
                           "00" // address length
                           "00" // address
                           ));
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("BIP155 TORv3 address with length 0 (should be 32)"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Valid I2P.
    s << MakeSpan(ParseHex("05"                               // network type (I2P)
                           "20"                               // address length
                           "a2894dabaec08c0051a481a6dac88b64" // address
                           "f98232ae42d4b6fd2fa81952dfe36a87"));
    s >> addr;
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsI2P());
    BOOST_CHECK(!addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(),
                      "ukeu3k5oycgaauneqgtnvselmt4yemvoilkln7jpvamvfx7dnkdq.b32.i2p");
    BOOST_REQUIRE(s.empty());

    // Invalid I2P, with bogus length.
    s << MakeSpan(ParseHex("05" // network type (I2P)
                           "03" // address length
                           "00" // address
                           ));
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("BIP155 I2P address with length 3 (should be 32)"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Valid CJDNS.
    s << MakeSpan(ParseHex("06"                               // network type (CJDNS)
                           "10"                               // address length
                           "fc000001000200030004000500060007" // address
                           ));
    s >> addr;
    BOOST_CHECK(addr.IsValid());
    BOOST_CHECK(addr.IsCJDNS());
    BOOST_CHECK(!addr.IsAddrV1Compatible());
    BOOST_CHECK_EQUAL(addr.ToString(), "fc00:1:2:3:4:5:6:7");
    BOOST_REQUIRE(s.empty());

    // Invalid CJDNS, with bogus length.
    s << MakeSpan(ParseHex("06" // network type (CJDNS)
                           "01" // address length
                           "00" // address
                           ));
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("BIP155 CJDNS address with length 1 (should be 16)"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Unknown, with extreme length.
    s << MakeSpan(ParseHex("aa"             // network type (unknown)
                           "fe00000002"     // address length (CompactSize's MAX_SIZE)
                           "01020304050607" // address
                           ));
    BOOST_CHECK_EXCEPTION(s >> addr, std::ios_base::failure,
                          HasReason("Address too long: 33554432 > 512"));
    BOOST_REQUIRE(!s.empty()); // The stream is not consumed on invalid input.
    s.clear();

    // Unknown, with reasonable length.
    s << MakeSpan(ParseHex("aa"       // network type (unknown)
                           "04"       // address length
                           "01020304" // address
                           ));
    s >> addr;
    BOOST_CHECK(!addr.IsValid());
    BOOST_REQUIRE(s.empty());

    // Unknown, with zero length.
    s << MakeSpan(ParseHex("aa" // network type (unknown)
                           "00" // address length
                           ""   // address
                           ));
    s >> addr;
    BOOST_CHECK(!addr.IsValid());
    BOOST_REQUIRE(s.empty());
}

// prior to PR #14728, this test triggers an undefined behavior
BOOST_AUTO_TEST_CASE(ipv4_peer_with_ipv6_addrMe_test)
{
    // set up local addresses; all that's necessary to reproduce the bug is
    // that a normal IPv4 address is among the entries, but if this address is
    // !IsRoutable the undefined behavior is easier to trigger deterministically
    {
        LOCK(cs_mapLocalHost);
        in_addr ipv4AddrLocal;
        ipv4AddrLocal.s_addr = 0x0100007f;
        CNetAddr addr = CNetAddr(ipv4AddrLocal);
        LocalServiceInfo lsi;
        lsi.nScore = 23;
        lsi.nPort = 42;
        mapLocalHost[addr] = lsi;
    }

    // create a peer with an IPv4 address
    in_addr ipv4AddrPeer;
    ipv4AddrPeer.s_addr = 0xa0b0c001;
    CAddress addr = CAddress(CService(ipv4AddrPeer, 7777), NODE_NETWORK);
    std::unique_ptr<CNode> pnode = MakeUnique<CNode>(0, NODE_NETWORK, 0, INVALID_SOCKET, addr, 0, 0, CAddress{}, std::string{}, ConnectionType::OUTBOUND_FULL_RELAY);
    pnode->fSuccessfullyConnected.store(true);

    // the peer claims to be reaching us via IPv6
    in6_addr ipv6AddrLocal;
    memset(ipv6AddrLocal.s6_addr, 0, 16);
    ipv6AddrLocal.s6_addr[0] = 0xcc;
    CAddress addrLocal = CAddress(CService(ipv6AddrLocal, 7777), NODE_NETWORK);
    pnode->SetAddrLocal(addrLocal);

    // before patch, this causes undefined behavior detectable with clang's -fsanitize=memory
    AdvertiseLocal(&*pnode);

    // suppress no-checks-run warning; if this test fails, it's by triggering a sanitizer
    BOOST_CHECK(1);
}


BOOST_AUTO_TEST_CASE(LimitedAndReachable_Network)
{
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV4), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV6), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_ONION), true);

    SetReachable(NET_IPV4, false);
    SetReachable(NET_IPV6, false);
    SetReachable(NET_ONION, false);

    BOOST_CHECK_EQUAL(IsReachable(NET_IPV4), false);
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV6), false);
    BOOST_CHECK_EQUAL(IsReachable(NET_ONION), false);

    SetReachable(NET_IPV4, true);
    SetReachable(NET_IPV6, true);
    SetReachable(NET_ONION, true);

    BOOST_CHECK_EQUAL(IsReachable(NET_IPV4), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_IPV6), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_ONION), true);
}

BOOST_AUTO_TEST_CASE(LimitedAndReachable_NetworkCaseUnroutableAndInternal)
{
    BOOST_CHECK_EQUAL(IsReachable(NET_UNROUTABLE), true);
    BOOST_CHECK_EQUAL(IsReachable(NET_INTERNAL), true);

    SetReachable(NET_UNROUTABLE, false);
    SetReachable(NET_INTERNAL, false);

    BOOST_CHECK_EQUAL(IsReachable(NET_UNROUTABLE), true); // Ignored for both networks
    BOOST_CHECK_EQUAL(IsReachable(NET_INTERNAL), true);
}

CNetAddr UtilBuildAddress(unsigned char p1, unsigned char p2, unsigned char p3, unsigned char p4)
{
    unsigned char ip[] = {p1, p2, p3, p4};

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sockaddr_in)); // initialize the memory block
    memcpy(&(sa.sin_addr), &ip, sizeof(ip));
    return CNetAddr(sa.sin_addr);
}


BOOST_AUTO_TEST_CASE(LimitedAndReachable_CNetAddr)
{
    CNetAddr addr = UtilBuildAddress(0x001, 0x001, 0x001, 0x001); // 1.1.1.1

    SetReachable(NET_IPV4, true);
    BOOST_CHECK_EQUAL(IsReachable(addr), true);

    SetReachable(NET_IPV4, false);
    BOOST_CHECK_EQUAL(IsReachable(addr), false);

    SetReachable(NET_IPV4, true); // have to reset this, because this is stateful.
}


BOOST_AUTO_TEST_CASE(LocalAddress_BasicLifecycle)
{
    CService addr = CService(UtilBuildAddress(0x002, 0x001, 0x001, 0x001), 1000); // 2.1.1.1:1000

    SetReachable(NET_IPV4, true);

    BOOST_CHECK_EQUAL(IsLocal(addr), false);
    BOOST_CHECK_EQUAL(AddLocal(addr, 1000), true);
    BOOST_CHECK_EQUAL(IsLocal(addr), true);

    RemoveLocal(addr);
    BOOST_CHECK_EQUAL(IsLocal(addr), false);
}

BOOST_AUTO_TEST_CASE(PoissonNextSend)
{
    g_mock_deterministic_tests = true;

    int64_t now = 5000;
    int average_interval_seconds = 600;

    auto poisson = ::PoissonNextSend(now, average_interval_seconds);
    std::chrono::microseconds poisson_chrono = ::PoissonNextSend(std::chrono::microseconds{now}, std::chrono::seconds{average_interval_seconds});

    BOOST_CHECK_EQUAL(poisson, poisson_chrono.count());

    g_mock_deterministic_tests = false;
}

BOOST_AUTO_TEST_CASE(large_message_budget)
{
    LargeMessageBudget budget{100};
    BOOST_CHECK(budget.Reserve(60));
    BOOST_CHECK(!budget.Reserve(41));
    BOOST_CHECK_EQUAL(budget.GetTotal(), 60U);
    BOOST_CHECK(budget.Reserve(40));
    BOOST_CHECK_EQUAL(budget.GetTotal(), 100U);
    BOOST_CHECK(!budget.Reserve(1));
    budget.Release(60);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 40U);
    BOOST_CHECK(budget.Reserve(60));
    budget.Release(40);
    budget.Release(60);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
}

static std::vector<unsigned char> SerializedMessageHeader(const std::string& command, uint32_t length)
{
    CDataStream stream{SER_NETWORK, INIT_PROTO_VERSION};
    stream << CMessageHeader{Params().MessageStart(), command.c_str(), length};
    return {stream.begin(), stream.end()};
}

// Feed a message header to the deserializer: returns the number of bytes taken, or -1 if the header is refused
static int ReadMessageHeader(TransportDeserializer& deserializer, const std::string& command, uint32_t length)
{
    const std::vector<unsigned char> header{SerializedMessageHeader(command, length)};
    return deserializer.Read((const char*)header.data(), header.size());
}

BOOST_AUTO_TEST_CASE(v1_transport_message_length_limits)
{
    const int header_size{CMessageHeader::HEADER_SIZE};
    std::atomic_bool handshake_complete{false};
    LargeMessageBudget budget{MAX_INBOUND_LARGE_MESSAGES_TOTAL};
    auto make_deserializer = [&](LargeMessageBudget* large_message_budget) {
        return MakeUnique<V1TransportDeserializer>(Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, large_message_budget);
    };

    // Before the version handshake, every message is limited to MAX_PROTOCOL_MESSAGE_LENGTH
    for (const std::string command : {NetMsgType::BLOCK, NetMsgType::CMPCTBLOCK, NetMsgType::TX}) {
        BOOST_CHECK_EQUAL(ReadMessageHeader(*make_deserializer(&budget), command, MAX_PROTOCOL_MESSAGE_LENGTH), header_size);
        BOOST_CHECK_EQUAL(ReadMessageHeader(*make_deserializer(&budget), command, MAX_PROTOCOL_MESSAGE_LENGTH + 1), -1);
    }
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);

    // After it, block and compact block messages may be up to MAX_BLOCK_MESSAGE_LENGTH, and only these
    handshake_complete = true;
    for (const std::string command : {NetMsgType::BLOCK, NetMsgType::CMPCTBLOCK}) {
        BOOST_CHECK_EQUAL(ReadMessageHeader(*make_deserializer(&budget), command, MAX_BLOCK_MESSAGE_LENGTH), header_size);
        BOOST_CHECK_EQUAL(ReadMessageHeader(*make_deserializer(&budget), command, MAX_BLOCK_MESSAGE_LENGTH + 1), -1);
    }
    for (const std::string command : {NetMsgType::TX, NetMsgType::BLOCKTXN, NetMsgType::HEADERS, NetMsgType::MWEBHEADER,
                                      NetMsgType::MWEBLEAFSET, NetMsgType::MWEBUTXOS, "badmsg"}) {
        BOOST_CHECK_EQUAL(ReadMessageHeader(*make_deserializer(&budget), command, MAX_PROTOCOL_MESSAGE_LENGTH), header_size);
        BOOST_CHECK_EQUAL(ReadMessageHeader(*make_deserializer(&budget), command, MAX_PROTOCOL_MESSAGE_LENGTH + 1), -1);
    }
    // None of these headers left anything counted (see v1_transport_large_message_budget)
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);

    // A peer whose large messages are not counted (an outbound peer) has the same limits
    auto uncounted{make_deserializer(nullptr)};
    BOOST_CHECK_EQUAL(ReadMessageHeader(*uncounted, NetMsgType::BLOCK, MAX_BLOCK_MESSAGE_LENGTH), header_size);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
}

// The header of a message of the given type whose payload is `length` zero bytes, with that payload's checksum
static std::vector<unsigned char> HeaderOfZeroPayload(const std::string& command, uint32_t length)
{
    CSerializedNetMsg msg;
    msg.m_type = command;
    msg.data.assign(length, 0);
    std::vector<unsigned char> header;
    V1TransportSerializer{}.prepareForTransport(msg, header);
    return header;
}

BOOST_AUTO_TEST_CASE(v1_transport_large_message_budget)
{
    // A large message counts against the budget with the payload bytes received so far, never with the length its
    // header announces; the peer whose next chunk would take the total over the limit is refused, and only that
    // peer's message stops counting; completion, a failed checksum and destruction (disconnection) release a message.
    const int header_size{CMessageHeader::HEADER_SIZE};
    const std::atomic_bool handshake_complete{true};
    // The shortest message that counts, and a limit with room for two of them and 1,000 bytes more
    const uint32_t large{MAX_PROTOCOL_MESSAGE_LENGTH + 1};
    const uint64_t limit{2 * uint64_t{large} + 1000};
    LargeMessageBudget budget{limit};
    auto make_deserializer = [&](LargeMessageBudget* large_message_budget) {
        return MakeUnique<V1TransportDeserializer>(Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, large_message_budget);
    };
    const std::vector<unsigned char> header{HeaderOfZeroPayload(NetMsgType::BLOCK, large)};
    const std::vector<char> zeros(large, 0);
    auto read_header = [&](TransportDeserializer& deserializer) { return deserializer.Read((const char*)header.data(), header.size()); };
    auto read_payload = [&](TransportDeserializer& deserializer, uint32_t bytes) { return deserializer.Read(zeros.data(), bytes); };

    // A header counts nothing, whatever length it announces; then the payload counts chunk by chunk as it arrives
    auto announced{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(ReadMessageHeader(*announced, NetMsgType::BLOCK, MAX_BLOCK_MESSAGE_LENGTH), header_size);
    auto first{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(read_header(*first), header_size);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
    BOOST_CHECK_EQUAL(read_payload(*first, 1), 1);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1U);
    BOOST_CHECK_EQUAL(read_payload(*first, 999999), 999999);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1000000U);

    // Messages up to MAX_PROTOCOL_MESSAGE_LENGTH do not count, nor do those of a peer without a budget (outbound)
    auto small{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(ReadMessageHeader(*small, NetMsgType::BLOCK, MAX_PROTOCOL_MESSAGE_LENGTH), header_size);
    BOOST_CHECK_EQUAL(read_payload(*small, MAX_PROTOCOL_MESSAGE_LENGTH - 1), (int)MAX_PROTOCOL_MESSAGE_LENGTH - 1);
    auto uncounted{make_deserializer(nullptr)};
    BOOST_CHECK_EQUAL(read_header(*uncounted), header_size);
    BOOST_CHECK_EQUAL(read_payload(*uncounted, large - 1), (int)large - 1);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1000000U);

    // A second peer sends all of its message but the last byte
    auto second{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(read_header(*second), header_size);
    BOOST_CHECK_EQUAL(read_payload(*second, large - 1), (int)large - 1);
    const uint64_t held{1000000 + uint64_t{large} - 1};
    BOOST_CHECK_EQUAL(budget.GetTotal(), held);

    // A third peer's chunk that would cross the limit is refused whole: Read() fails and nothing of it counts
    auto third{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(read_header(*third), header_size);
    BOOST_CHECK_EQUAL(read_payload(*third, limit - held + 1), -1);
    BOOST_CHECK_EQUAL(budget.GetTotal(), held);

    // A fourth's chunk may take the total exactly to the limit. Messages that do not count still arrive then, but
    // the fourth's next byte is refused, which releases all that its message held; the others keep theirs
    auto fourth{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(read_header(*fourth), header_size);
    BOOST_CHECK_EQUAL(read_payload(*fourth, limit - held), (int)(limit - held));
    BOOST_CHECK_EQUAL(budget.GetTotal(), limit);
    BOOST_CHECK_EQUAL(read_payload(*small, 1), 1);
    BOOST_CHECK(small->Complete());
    BOOST_CHECK_EQUAL(read_payload(*uncounted, 1), 1);
    BOOST_CHECK(uncounted->Complete());
    BOOST_CHECK_EQUAL(read_payload(*fourth, 1), -1);
    BOOST_CHECK_EQUAL(budget.GetTotal(), held);

    // Completing a message releases its bytes; the message keeps its whole payload
    BOOST_CHECK_EQUAL(read_payload(*second, 1), 1);
    BOOST_REQUIRE(second->Complete());
    uint32_t out_err_raw_size{0};
    const Optional<CNetMessage> msg{second->GetMessage(std::chrono::microseconds{0}, out_err_raw_size)};
    BOOST_REQUIRE(msg);
    BOOST_CHECK_EQUAL(msg->m_command, NetMsgType::BLOCK);
    BOOST_CHECK_EQUAL(msg->m_message_size, large);
    BOOST_CHECK_EQUAL(msg->m_recv.size(), large);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1000000U);

    // So does completing one that fails its checksum (it is dropped), and a header refused for its length holds nothing
    auto corrupt{make_deserializer(&budget)};
    BOOST_CHECK_EQUAL(ReadMessageHeader(*corrupt, NetMsgType::CMPCTBLOCK, large), header_size);
    BOOST_CHECK_EQUAL(read_payload(*corrupt, large), (int)large);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1000000U + large);
    BOOST_REQUIRE(corrupt->Complete());
    BOOST_CHECK(!corrupt->GetMessage(std::chrono::microseconds{0}, out_err_raw_size));
    BOOST_CHECK_EQUAL(out_err_raw_size, header_size + large);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1000000U);
    BOOST_CHECK_EQUAL(ReadMessageHeader(*corrupt, NetMsgType::BLOCK, MAX_BLOCK_MESSAGE_LENGTH + 1), -1);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 1000000U);

    // Destroying a deserializer (its peer disconnects) releases the bytes of its partly received message
    first.reset();
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
}

BOOST_AUTO_TEST_CASE(v1_transport_large_message_budget_interleavings)
{
    // Peers start, send, finish and abandon messages in a random but fixed interleaving. After every step the
    // budget's total equals the total the rule predicts (the payload bytes received of the unfinished messages over
    // MAX_PROTOCOL_MESSAGE_LENGTH of the peers that have the budget) and never exceeds the limit, and exactly the
    // chunks the rule says do not fit are refused.
    FastRandomContext rng{/* fDeterministic */ true};
    const int header_size{CMessageHeader::HEADER_SIZE};
    const std::atomic_bool handshake_complete{true};
    const uint32_t large{MAX_PROTOCOL_MESSAGE_LENGTH + 1};
    const uint32_t max_length{2 * MAX_PROTOCOL_MESSAGE_LENGTH}; // message lengths stay below this to keep the test light
    const uint64_t limit{3 * uint64_t{large}};
    LargeMessageBudget budget{limit};
    const std::vector<char> zeros(max_length, 0);

    struct Peer {
        bool counted{false};                                    // whether its deserializer has the budget (inbound)
        std::unique_ptr<V1TransportDeserializer> deserializer;
        uint32_t length{0};                                     // length of the message it is sending, or 0
        uint32_t received{0};                                   // payload bytes of that message received
    };
    std::vector<Peer> peers(6);
    auto connect = [&](Peer& peer) {
        peer.deserializer = MakeUnique<V1TransportDeserializer>(Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, peer.counted ? &budget : nullptr);
        peer.length = peer.received = 0;
    };
    for (size_t i = 0; i < peers.size(); ++i) {
        peers[i].counted = i < 4;
        connect(peers[i]);
    }
    auto expected_total = [&]() {
        uint64_t total{0};
        for (const Peer& peer : peers) {
            if (peer.counted && peer.length > MAX_PROTOCOL_MESSAGE_LENGTH) total += peer.received;
        }
        return total;
    };

    int refused_headers{0}, refused_chunks{0}, completed_large{0}, disconnected{0};
    for (int step = 0; step < 3000; ++step) {
        Peer& peer = peers[rng.randrange(peers.size())];
        if (peer.length == 0) {
            if (rng.randrange(8) == 0) {
                // A header over the length limit is refused before anything counts; its peer is disconnected
                BOOST_CHECK_EQUAL(ReadMessageHeader(*peer.deserializer, NetMsgType::BLOCK, MAX_BLOCK_MESSAGE_LENGTH + 1), -1);
                connect(peer);
                ++refused_headers;
            } else {
                const bool is_large{rng.randbool()};
                peer.length = is_large ? large + rng.randrange(max_length - large) : 1 + rng.randrange(MAX_PROTOCOL_MESSAGE_LENGTH);
                const std::string command{rng.randbool() ? NetMsgType::BLOCK : NetMsgType::CMPCTBLOCK};
                BOOST_CHECK_EQUAL(ReadMessageHeader(*peer.deserializer, command, peer.length), header_size);
            }
        } else if (rng.randrange(64) == 0) {
            // The peer disconnects in the middle of its message
            connect(peer);
            ++disconnected;
        } else {
            const uint32_t bytes{1 + (uint32_t)rng.randrange(std::min<uint32_t>(peer.length - peer.received, 1000000))};
            const bool counts{peer.counted && peer.length > MAX_PROTOCOL_MESSAGE_LENGTH};
            const bool fits{!counts || expected_total() + bytes <= limit};
            BOOST_CHECK_EQUAL(peer.deserializer->Read(zeros.data(), bytes), fits ? (int)bytes : -1);
            if (!fits) {
                connect(peer); // the node disconnects a peer whose input is refused
                ++refused_chunks;
            } else if ((peer.received += bytes) == peer.length) {
                BOOST_REQUIRE(peer.deserializer->Complete());
                uint32_t out_err_raw_size{0};
                peer.deserializer->GetMessage(std::chrono::microseconds{0}, out_err_raw_size); // dropped: the checksum is zero
                if (counts) ++completed_large;
                peer.length = peer.received = 0;
            }
        }
        BOOST_CHECK_EQUAL(budget.GetTotal(), expected_total());
        BOOST_CHECK_LE(budget.GetTotal(), limit);
    }
    // The interleaving exercised every path
    BOOST_CHECK_GT(refused_headers, 0);
    BOOST_CHECK_GT(refused_chunks, 0);
    BOOST_CHECK_GT(completed_large, 0);
    BOOST_CHECK_GT(disconnected, 0);
    peers.clear();
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
}

BOOST_AUTO_TEST_CASE(cnode_large_messages)
{
    // An inbound CNode counts the bytes it receives of a large message once the handshake is complete, and releases
    // them when it is destroyed; a CNode without a budget (an outbound peer) counts nothing.
    LargeMessageBudget budget{MAX_INBOUND_LARGE_MESSAGES_TOTAL};
    // 127.0.0.1:7777, built from its four bytes. One number in braces cannot initialize an in_addr portably: its
    // members differ between systems (on Windows the first one is four single bytes, and the number does not fit
    // into the first of them).
    const CAddress addr{CService{UtilBuildAddress(0x7f, 0x00, 0x00, 0x01), 7777}, NODE_NETWORK};
    const std::vector<unsigned char> header{SerializedMessageHeader(NetMsgType::BLOCK, MAX_BLOCK_MESSAGE_LENGTH)};
    const std::vector<unsigned char> part(1000, 0); // the first bytes of its payload
    bool complete;

    // An inbound peer: refused before the version handshake, counted after it
    auto inbound{MakeUnique<CNode>(0, NODE_NETWORK, 0, INVALID_SOCKET, addr, 0, 0, CAddress{}, std::string{}, ConnectionType::INBOUND, false, &budget)};
    BOOST_CHECK(!inbound->ReceiveMsgBytes((const char*)header.data(), header.size(), complete));
    inbound->fSuccessfullyConnected = true;
    BOOST_CHECK(inbound->ReceiveMsgBytes((const char*)header.data(), header.size(), complete));
    BOOST_CHECK(!complete);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
    BOOST_CHECK(inbound->ReceiveMsgBytes((const char*)part.data(), part.size(), complete));
    BOOST_CHECK(!complete);
    BOOST_CHECK_EQUAL(budget.GetTotal(), part.size());
    inbound.reset();
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);

    // A peer created without a budget (as outbound peers are): accepted after the handshake, not counted
    auto outbound{MakeUnique<CNode>(1, NODE_NETWORK, 0, INVALID_SOCKET, addr, 0, 0, CAddress{}, std::string{}, ConnectionType::OUTBOUND_FULL_RELAY)};
    BOOST_CHECK(!outbound->ReceiveMsgBytes((const char*)header.data(), header.size(), complete));
    outbound->fSuccessfullyConnected = true;
    BOOST_CHECK(outbound->ReceiveMsgBytes((const char*)header.data(), header.size(), complete));
    BOOST_CHECK(outbound->ReceiveMsgBytes((const char*)part.data(), part.size(), complete));
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);
}

// A CDataStream whose allocation can be read, to see which buffer a message was given
struct StreamWithCapacity : CDataStream {
    explicit StreamWithCapacity(CDataStream&& stream) : CDataStream(std::move(stream)) {}
    size_t capacity() const { return vch.capacity(); }
};

BOOST_AUTO_TEST_CASE(v1_transport_large_message_refused_buffer)
{
    // When a chunk is refused, the buffer of its message is freed together with the message's count: the next
    // message of the same deserializer gets a buffer of its own size, not the refused message's allocation.
    // (The node disconnects a peer whose input is refused; the test reads on only to see the buffer.)
    const int header_size{CMessageHeader::HEADER_SIZE};
    const std::atomic_bool handshake_complete{true};
    const uint32_t large{MAX_PROTOCOL_MESSAGE_LENGTH + 1};
    const uint32_t stored{1000000};
    LargeMessageBudget budget{stored};
    V1TransportDeserializer deserializer{Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, &budget};
    const std::vector<char> zeros(stored, 0);
    BOOST_CHECK_EQUAL(ReadMessageHeader(deserializer, NetMsgType::BLOCK, large), header_size);
    BOOST_CHECK_EQUAL(deserializer.Read(zeros.data(), stored), (int)stored);
    BOOST_CHECK_EQUAL(budget.GetTotal(), stored);
    BOOST_CHECK_EQUAL(deserializer.Read(zeros.data(), 1), -1);
    BOOST_CHECK_EQUAL(budget.GetTotal(), 0U);

    const std::vector<unsigned char> header{HeaderOfZeroPayload(NetMsgType::PING, 8)};
    BOOST_CHECK_EQUAL(deserializer.Read((const char*)header.data(), header.size()), header_size);
    BOOST_CHECK_EQUAL(deserializer.Read(zeros.data(), 8), 8);
    BOOST_REQUIRE(deserializer.Complete());
    uint32_t out_err_raw_size{0};
    Optional<CNetMessage> msg{deserializer.GetMessage(std::chrono::microseconds{0}, out_err_raw_size)};
    BOOST_REQUIRE(msg);
    BOOST_CHECK_LT(StreamWithCapacity{std::move(msg->m_recv)}.capacity(), stored);
}

BOOST_AUTO_TEST_CASE(v1_transport_large_message_end_of_message)
{
    // A read that brings the last bytes of a large message together with bytes of the next message counts only the
    // bytes that belong to the message, so a message that fits exactly is not refused for what follows it.
    const int header_size{CMessageHeader::HEADER_SIZE};
    const std::atomic_bool handshake_complete{true};
    const uint32_t large{MAX_PROTOCOL_MESSAGE_LENGTH + 1};
    LargeMessageBudget budget{large};
    V1TransportDeserializer deserializer{Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, &budget};
    const std::vector<char> zeros(large + 100, 0);
    BOOST_CHECK_EQUAL(ReadMessageHeader(deserializer, NetMsgType::BLOCK, large), header_size);
    BOOST_CHECK_EQUAL(deserializer.Read(zeros.data(), large + 100), (int)large);
    BOOST_CHECK_EQUAL(budget.GetTotal(), large);
    BOOST_CHECK(deserializer.Complete());
}

BOOST_AUTO_TEST_CASE(v1_transport_large_message_start)
{
    // A counted message starts (for the time limit LARGE_MESSAGE_TIMEOUT) when its first bytes are counted, keeps that
    // start while the rest arrives, and has none again once it stops counting, whether it completes or is refused.
    // A header alone, a message up to MAX_PROTOCOL_MESSAGE_LENGTH and a peer without a budget have no start.
    const int header_size{CMessageHeader::HEADER_SIZE};
    const std::atomic_bool handshake_complete{true};
    const uint32_t large{MAX_PROTOCOL_MESSAGE_LENGTH + 1};
    LargeMessageBudget budget{MAX_INBOUND_LARGE_MESSAGES_TOTAL};
    const std::vector<char> zeros(large, 0);
    uint32_t out_err_raw_size{0};

    V1TransportDeserializer counted{Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, &budget};
    SetMockTime(1000);
    BOOST_CHECK_EQUAL(ReadMessageHeader(counted, NetMsgType::BLOCK, large), header_size);
    BOOST_CHECK_EQUAL(counted.GetLargeMessageStart().count(), 0);
    SetMockTime(1100);
    BOOST_CHECK_EQUAL(counted.Read(zeros.data(), 1), 1);
    BOOST_CHECK_EQUAL(counted.GetLargeMessageStart().count(), 1100);
    SetMockTime(1200);
    BOOST_CHECK_EQUAL(counted.Read(zeros.data(), large - 2), (int)large - 2);
    BOOST_CHECK_EQUAL(counted.GetLargeMessageStart().count(), 1100);
    BOOST_CHECK_EQUAL(counted.Read(zeros.data(), 1), 1);
    BOOST_REQUIRE(counted.Complete());
    counted.GetMessage(std::chrono::microseconds{0}, out_err_raw_size);
    BOOST_CHECK_EQUAL(counted.GetLargeMessageStart().count(), 0);

    LargeMessageBudget small_budget{10};
    V1TransportDeserializer refused{Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, &small_budget};
    BOOST_CHECK_EQUAL(ReadMessageHeader(refused, NetMsgType::BLOCK, large), header_size);
    BOOST_CHECK_EQUAL(refused.Read(zeros.data(), 10), 10);
    BOOST_CHECK_EQUAL(refused.GetLargeMessageStart().count(), 1200);
    BOOST_CHECK_EQUAL(refused.Read(zeros.data(), 1), -1);
    BOOST_CHECK_EQUAL(refused.GetLargeMessageStart().count(), 0);

    V1TransportDeserializer small{Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, &budget};
    BOOST_CHECK_EQUAL(ReadMessageHeader(small, NetMsgType::BLOCK, MAX_PROTOCOL_MESSAGE_LENGTH), header_size);
    BOOST_CHECK_EQUAL(small.Read(zeros.data(), 1), 1);
    BOOST_CHECK_EQUAL(small.GetLargeMessageStart().count(), 0);
    V1TransportDeserializer uncounted{Params(), 0, SER_NETWORK, INIT_PROTO_VERSION, handshake_complete, nullptr};
    BOOST_CHECK_EQUAL(ReadMessageHeader(uncounted, NetMsgType::BLOCK, large), header_size);
    BOOST_CHECK_EQUAL(uncounted.Read(zeros.data(), 1), 1);
    BOOST_CHECK_EQUAL(uncounted.GetLargeMessageStart().count(), 0);
    SetMockTime(0);
}

//! Decode a fixed seed list the way the node reads it (ConvertSeeds in net.cpp).
static std::vector<std::string> DecodeFixedSeeds(const std::vector<uint8_t>& seeds)
{
    std::vector<std::string> endpoints;
    CDataStream s(seeds, SER_NETWORK, PROTOCOL_VERSION | ADDRV2_FORMAT);
    while (!s.eof()) {
        CService endpoint;
        s >> endpoint;
        endpoints.push_back(endpoint.ToString());
    }
    return endpoints;
}

BOOST_AUTO_TEST_CASE(fixed_seeds)
{
    // The lists in contrib/seeds/nodes_main.txt and nodes_test.txt
    const std::vector<std::string> expected_main{
        "118.189.201.104:9574",
        "118.189.201.104:9588",
        "118.189.201.104:9598",
        "89.185.100.228:9574",
    };
    const std::vector<std::string> seeds_main{DecodeFixedSeeds(CreateChainParams(*m_node.args, CBaseChainParams::MAIN)->FixedSeeds())};
    BOOST_CHECK_EQUAL_COLLECTIONS(seeds_main.begin(), seeds_main.end(), expected_main.begin(), expected_main.end());
    BOOST_CHECK(CreateChainParams(*m_node.args, CBaseChainParams::TESTNET)->FixedSeeds().empty());
}

BOOST_AUTO_TEST_CASE(onion_service_target_port)
{
    // The listener for inbound Tor connections binds 127.0.0.1 at this port. The node binds it after its RPC
    // server has bound 127.0.0.1 at the RPC port and after its ordinary listeners have bound the P2P port (on
    // every address by default): on either of those ports the bind fails and the listener never exists.
    for (const std::string& chain : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET, CBaseChainParams::SIGNET, CBaseChainParams::REGTEST}) {
        const auto base_params{CreateBaseChainParams(chain)};
        const int onion_port{base_params->OnionServiceTargetPort()};
        const int p2p_port{CreateChainParams(*m_node.args, chain)->GetDefaultPort()};
        BOOST_CHECK_MESSAGE(onion_port != p2p_port, chain << ": the onion service target port " << onion_port << " is the P2P port");
        BOOST_CHECK_MESSAGE(onion_port != base_params->RPCPort(), chain << ": the onion service target port " << onion_port << " is the RPC port");
    }
}

BOOST_AUTO_TEST_SUITE_END()
