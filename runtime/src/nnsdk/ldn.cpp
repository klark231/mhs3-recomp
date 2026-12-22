// nn::ldn (Local Play) over IP. The phone has no radio that speaks the Switch's protocol, so a network the game creates
// is a TCP service instead, reached two ways:
//  - through hub servers (the protocol of MHGU for Android's server/): a created network is listed
//    there for players with the same matchmaking key, the game's Scan shows the listed ones, and Connect joins one
//    through the server, which splices the player's connection to one the host opens for it. Nobody forwards a port.
//    Hubs are listed under this port's own link protocol (kLinkProtocol), so this port only ever sees its own game's hubs.
//  - directly: the host also listens on a TCP port (<datos>/hub_port, 0: off), and Scan asks the addresses in
//    <datos>/hub_hosts (one host[:port] per line) for their network, and the phones on the same Wi-Fi or hotspot, found
//    by themselves: Scan broadcasts a probe ("MHSL", u16 link protocol, room[16]) to UDP port kDiscoveryPort on each
//    local network, and a host with the same matchmaking key answers "MHSH", u16 its TCP port.
// The game's packets go by UDP when that gets through, else down the same connection (the host relays them between its
// players; see "game packets by UDP" below): socket.cpp hands every datagram for a 169.254.x.x address to
// ldn_net::send, and the ones that arrive are delivered to the game's socket by a loopback helper (ldn_net.h).
//
// Settings (the game folder, written by the app's Multiplayer settings): hub_servers (one host[:port] per line;
// "#" in front: kept in the list but not used; missing: the default server; "off": none), hub_key (the matchmaking key: only its SHA-256 is sent), hub_hosts,
// hub_port. Read when a network is created or searched for.
//
// Newer hub servers (MHGU Relink's Rust mhgu-hub, "link protocol 4") differ from the first ones in two ways that matter here:
// they turn away a link protocol above their -max-proto (100 unless the owner changed it), which kLinkProtocol and
// kLinkProtocolV1 are, and they answer a LIST for any protocol from 4 up with HUBS4 (u32 count, count x (u64 id, u16 link
// protocol, code[8], NetworkInfo)) instead of HUBS. So a search takes both answers, and a server that answers ERR_VERSION to
// kLinkProtocol is spoken to under kLinkProtocolHub (below) instead, with the code[8] a HOST may carry after the
// NetworkInfo left empty. The older servers are spoken to exactly as before.
//
// Server control frames: u32 size (of what follows), u8 type, payload, little endian. The first one has a header:
// "MHGS", u16 server protocol (1), u16 link protocol, room[16] (SHA-256 of the key, the first 16 bytes; zeros without
// a key). LIST -> HUBS (u32 count, count x (u64 id, NetworkInfo)); HOST + NetworkInfo -> HOSTED (u64 id), then UPDATE
// / PING from the host and INCOMING (u64 ticket) / PING to it; ATTACH + ticket and JOIN + hub id -> SPLICED (u32 pair,
// u64 secret: for the server's UDP relay, servers without one send nothing), after which the connection is a link.
//
// Link frames (this port's, over a spliced or direct connection): the same u32 size + u8 type framing.
//   HELLO   station -> host  u16 link version, u16 local communication version, u8 query only, mac[6], name[33]
//   WELCOME host -> station  u8 node id, u32 address, NetworkInfo, u32 UDP token
//   INFO    host -> station  NetworkInfo (players joined or left, advertise data changed; also a query's answer)
//   DATA    both ways        u32 from, u16 from port, u32 to, u16 to port, datagram
//   BYE     both ways        u32 reason
//   PING    both ways, every 10 s: either end gives up on a link that has said nothing for 30 s
//   REJECT  host -> station  u32 reason
//
// MakeIpv4Address is called by ~6000 of the game's static constructors, before nnMain and nnsdk_attach: it can't
// depend on anything.

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "nnsdk/ldn_net.h"
#include "nnsdk/os.h"
#include "nnsdk/types.h"

namespace nn::ldn {

struct Ipv4Address {
    uint32_t raw;
};
struct SubnetMask {
    uint32_t raw;
};
struct NetworkInfo;
struct NetworkConfig;
struct ScanFilter;
struct SecurityConfig;
struct SecurityParameter;
struct UserConfig;
struct AddressEntry;

enum State {
    State_None = 0,
    State_Initialized = 1,
    State_AccessPoint = 2,
    State_AccessPointCreated = 3,
    State_Station = 4,
    State_StationConnected = 5,
    State_Error = 6,
};
enum DisconnectReason {
    DisconnectReason_None = 0,
    DisconnectReason_User = 1,
    DisconnectReason_DestroyedByUser = 3,
    DisconnectReason_SignalLost = 6,
};
enum AcceptPolicy {};
enum ConnectOption {};

namespace {

// ---- the SDK's structures, as bytes ----------------------------------------------------------------------------------

constexpr size_t kInfoSize = 0x480;
constexpr size_t kNiLocalId = 0x00, kNiSceneId = 0x0A, kNiSessionId = 0x10, kNiBssid = 0x20, kNiSsidLen = 0x26,
                 kNiSsid = 0x27, kNiChannel = 0x48, kNiLinkLevel = 0x4A, kNiNetType = 0x4B, kNiSecParam = 0x50,
                 kNiSecMode = 0x60, kNiAcceptPolicy = 0x62, kNiNodeMax = 0x66, kNiNodeCount = 0x67, kNiNodes = 0x68,
                 kNiAdvSize = 0x26A, kNiAdv = 0x26C;
constexpr size_t kNodeSize = 0x40, kNodeAddr = 0x00, kNodeMac = 0x04, kNodeId = 0x0A, kNodeConnected = 0x0B,
                 kNodeName = 0x0C, kNodeLcv = 0x2E;
constexpr size_t kCfgLocalId = 0x00, kCfgSceneId = 0x0A, kCfgChannel = 0x10, kCfgNodeMax = 0x12, kCfgLcv = 0x14,
                 kCfgSize = 0x20;
constexpr size_t kFilterSessionId = 0x10, kFilterNetType = 0x20, kFilterBssid = 0x24, kFilterSsidLen = 0x2A,
                 kFilterSsid = 0x2B, kFilterFlags = 0x5C;
constexpr uint32_t kFilterLocalId = 1, kFilterSession = 2, kFilterNetworkType = 4, kFilterMac = 8, kFilterSsidFlag = 16,
                   kFilterScene = 32;
constexpr size_t kNameSize = 33;
constexpr int kMaxNodes = 8;
constexpr size_t kAdvertiseDataSizeMax = 0x180;

constexpr Result kResultAdvertiseDataTooLarge{203 | (10 << 9)};
constexpr Result kResultConnectionFailed{203 | (31 << 9)};
constexpr Result kResultBadState{203 | (32 << 9)};

uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t get32(const uint8_t* p) { return get16(p) | uint32_t{get16(p + 2)} << 16; }
uint64_t get64(const uint8_t* p) { return get32(p) | uint64_t{get32(p + 4)} << 32; }
void put16(uint8_t* p, uint16_t v) { p[0] = static_cast<uint8_t>(v), p[1] = static_cast<uint8_t>(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, static_cast<uint16_t>(v)), put16(p + 2, static_cast<uint16_t>(v >> 16)); }
void put64(uint8_t* p, uint64_t v) { put32(p, static_cast<uint32_t>(v)), put32(p + 4, static_cast<uint32_t>(v >> 32)); }
void add16(std::vector<uint8_t>& b, uint16_t v) { b.push_back(static_cast<uint8_t>(v)), b.push_back(static_cast<uint8_t>(v >> 8)); }
void add32(std::vector<uint8_t>& b, uint32_t v) { add16(b, static_cast<uint16_t>(v)), add16(b, static_cast<uint16_t>(v >> 16)); }
void add64(std::vector<uint8_t>& b, uint64_t v) { add32(b, static_cast<uint32_t>(v)), add32(b, static_cast<uint32_t>(v >> 32)); }

using Info = std::array<uint8_t, kInfoSize>;

// ---- settings ---------------------------------------------------------------------------------------------------------

constexpr uint16_t kServerProtocol = 1;
constexpr uint16_t kLinkProtocol = 0x5033;  // 'P', 3: Persona 3 Reload's hubs, apart from God Eater 3's (0x4733), MH Stories 2's (0x5302), MH Rise's (0x5202), MHGU's (2, 3) and MH4U's (0x4D01)
constexpr uint16_t kLinkVersion = 2;         // 2: UDP and pings both ways
// Builds before the UDP links: TCP only, the station pings the host, and they list under their own link protocol. A
// host lists itself under both and takes their hellos too; a search lists both, and a join speaks the hub's version.
constexpr uint16_t kLinkProtocolV1 = 0x5031, kLinkVersionV1 = 1;
// For hub servers that turn kLinkProtocol away with ERR_VERSION (a -max-proto of 100 or so): small enough to pass, and
// outside the 3-4 that MHGU's hubs pool under, so this port's hubs still stay apart from MHGU's, MH Rise's, MH Stories 2's and God Eater 3's. The link frames are
// kLinkVersion's: a hub server only splices them.
constexpr uint16_t kLinkProtocolHub = 0x50;  // 'P' (God Eater 3's is 0x47, MH Stories 2's 0x53, MH Rise's 0x52)
constexpr uint32_t kErrVersion = 4;
constexpr uint16_t kDefaultPort = 39510;
constexpr uint16_t kDiscoveryPort = 39513;  // (MH Rise's port uses 39511, MH Stories 2's 39512)
// (UDP: phones on the same network finding each other's hubs)
constexpr int kDiscoveryMs = 600;
// (Not the MHGU hub servers: their owners asked for other games' hubs to stay off them.)
constexpr const char* kDefaultServers[] = {"meoli.viewdns.net"};
constexpr const char* kRetiredServer = "morerokk-mhgurecomp-ldnserver.duckdns.org";  // never used, even if listed

struct Endpoint {
    std::string host;
    uint16_t port = kDefaultPort;
};

std::string data_path(const char* name) {
    const char* data = getenv("NIER_DATA");
    return std::string(data ? data : ".") + "/" + name;
}

std::vector<std::string> read_lines(const char* name) {
    std::vector<std::string> out;
    std::ifstream f(data_path(name));
    for (std::string line; std::getline(f, line);) {
        const size_t a = line.find_first_not_of(" \t\r"), b = line.find_last_not_of(" \t\r");
        if (a != std::string::npos) out.push_back(line.substr(a, b - a + 1));
    }
    return out;
}

Endpoint parse_endpoint(std::string s) {
    for (const char* scheme : {"http://", "https://", "tcp://"})
        if (s.rfind(scheme, 0) == 0) s = s.substr(strlen(scheme));
    if (const size_t slash = s.find('/'); slash != std::string::npos) s.resize(slash);
    Endpoint e;
    if (const size_t colon = s.rfind(':'); colon != std::string::npos && s.find(':') == colon) {
        e.port = static_cast<uint16_t>(std::clamp(atoi(s.c_str() + colon + 1), 1, 65535));
        s.resize(colon);
    }
    e.host = s;
    return e;
}

std::vector<Endpoint> hub_servers() {
    std::vector<std::string> lines = read_lines("hub_servers");
    std::vector<Endpoint> out;
    if (lines.empty())
        for (const char* s : kDefaultServers) lines.push_back(s);
    for (const std::string& l : lines) {
        if (l == "off") return {};
        if (l.empty() || l[0] == '#') continue;
        Endpoint e = parse_endpoint(l);
        if (e.host == kRetiredServer) continue;  // (an older list saved with it)
        out.push_back(e);
    }
    return out;
}

std::vector<Endpoint> search_hosts() {
    std::vector<Endpoint> out;
    for (const std::string& l : read_lines("hub_hosts"))
        if (!l.empty() && l[0] != '#') out.push_back(parse_endpoint(l));
    return out;
}

uint16_t listen_port() {
    const std::vector<std::string> l = read_lines("hub_port");
    if (l.empty()) return kDefaultPort;
    return static_cast<uint16_t>(std::clamp(atoi(l[0].c_str()), 0, 65535));
}

// SHA-256, for the matchmaking key's room (FIPS 180-4)
void sha256(const uint8_t* data, size_t size, uint8_t out[32]) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
        0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
        0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
        0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::vector<uint8_t> m(data, data + size);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; i--) m.push_back(static_cast<uint8_t>(uint64_t{size} * 8 >> (8 * i)));
    auto rotr = [](uint32_t x, int n) { return x >> n | x << (32 - n); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = uint32_t{m[off + 4 * i]} << 24 | uint32_t{m[off + 4 * i + 1]} << 16 | uint32_t{m[off + 4 * i + 2]} << 8 |
                   m[off + 4 * i + 3];
        for (int i = 16; i < 64; i++) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
    }
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 4; j++) out[4 * i + j] = static_cast<uint8_t>(h[i] >> (24 - 8 * j));
}

std::array<uint8_t, 16> room_of_key() {
    std::array<uint8_t, 16> room{};
    const std::vector<std::string> l = read_lines("hub_key");
    if (l.empty() || l[0].empty()) return room;
    uint8_t digest[32];
    sha256(reinterpret_cast<const uint8_t*>(l[0].data()), l[0].size(), digest);
    memcpy(room.data(), digest, 16);
    return room;
}

uint64_t random64() {
    static std::mt19937_64 rng{std::random_device{}() ^ static_cast<uint64_t>(
                                   std::chrono::steady_clock::now().time_since_epoch().count())};
    static std::mutex m;
    std::lock_guard lock(m);
    return rng();
}

// ---- sockets ----------------------------------------------------------------------------------------------------------

constexpr int kConnectTimeoutMs = 4000;
constexpr int kAnswerTimeoutMs = 6000;
constexpr size_t kMaxServerFrame = 65600;
constexpr size_t kMaxLinkFrame = 16384;

int connect_to(const Endpoint& e, int timeout_ms) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port[8];
    snprintf(port, sizeof port, "%u", e.port);
    if (getaddrinfo(e.host.c_str(), port, &hints, &res) != 0 || !res) {
        printf("[ldn] %s: can't resolve the name\n", e.host.c_str());
        return -1;
    }
    int fd = -1;
    for (addrinfo* a = res; a && fd < 0; a = a->ai_next) {
        fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) break;
        if (::connect(fd, a->ai_addr, a->ai_addrlen) != 0 && errno != EINPROGRESS) {
            ::close(fd), fd = -1;
            continue;
        }
        pollfd p{fd, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof err;
        if (poll(&p, 1, timeout_ms) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err) {
            ::close(fd), fd = -1;
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    }
    freeaddrinfo(res);
    if (fd < 0) printf("[ldn] %s:%u: no connection\n", e.host.c_str(), e.port);
    return fd;
}

bool send_all(int fd, const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (size) {
        const ssize_t n = ::send(fd, p, size, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n, size -= static_cast<size_t>(n);
    }
    return true;
}

bool recv_all(int fd, void* data, size_t size, int timeout_ms) {
    auto* p = static_cast<uint8_t*>(data);
    while (size) {
        if (timeout_ms >= 0) {
            pollfd pf{fd, POLLIN, 0};
            if (poll(&pf, 1, timeout_ms) != 1) return false;
        }
        const ssize_t n = ::recv(fd, p, size, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n, size -= static_cast<size_t>(n);
    }
    return true;
}

std::vector<uint8_t> make_frame(uint8_t type, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> f;
    add32(f, static_cast<uint32_t>(payload.size() + 1));
    f.push_back(type);
    f.insert(f.end(), payload.begin(), payload.end());
    return f;
}

// One frame; timeout_ms < 0: wait as long as it takes. False on a closed connection, a timeout or a bad size.
bool read_frame(int fd, uint8_t* type, std::vector<uint8_t>* payload, size_t max, int timeout_ms) {
    uint8_t head[4];
    if (!recv_all(fd, head, 4, timeout_ms)) return false;
    const uint32_t size = get32(head);
    if (size < 1 || size > max + 1) return false;
    std::vector<uint8_t> body(size);
    if (!recv_all(fd, body.data(), size, timeout_ms < 0 ? -1 : std::max(timeout_ms, 3000))) return false;
    *type = body[0];
    payload->assign(body.begin() + 1, body.end());
    return true;
}

// ---- the hub server's protocol ---------------------------------------------------------------------------------------

enum : uint8_t { kList = 1, kHost = 2, kAttach = 3, kJoin = 4, kUpdate = 5, kPing = 6 };
enum : uint8_t { kHubs = 16, kHosted = 17, kIncoming = 18, kSpliced = 19, kError = 20, kHubs4 = 21 };

// The server turned our link protocol away (ERR_VERSION)
bool refused_version(uint8_t type, const std::vector<uint8_t>& p) {
    return type == kError && p.size() >= 4 && get32(p.data()) == kErrVersion;
}

std::vector<uint8_t> server_header(const std::array<uint8_t, 16>& room, uint16_t protocol = kLinkProtocol) {
    std::vector<uint8_t> h = {'M', 'H', 'G', 'S'};
    add16(h, kServerProtocol);
    add16(h, protocol);
    h.insert(h.end(), room.begin(), room.end());
    return h;
}

// ---- link frames ------------------------------------------------------------------------------------------------------

enum : uint8_t { kHello = 1, kWelcome = 2, kInfoFrame = 3, kData = 4, kBye = 5, kLinkPing = 6, kReject = 7 };
constexpr size_t kDataHeader = 12;
constexpr int64_t kLinkPingMs = 10000, kLinkSilenceMs = 30000;

struct Link {
    int fd = -1;
    std::mutex send_mutex;
    int node = -1;           // host side: the station's node id (1..7)
    uint16_t version = kLinkVersion;  // the other end's (kLinkVersionV1: no UDP, no pings from the host's side)
    uint32_t address = 0;    // host side: its address
    const char* why = "it left";  // host side: why it left, for the log
    std::atomic<bool> open{true};
    // UDP (below): the station's token, the hub server's relay pair and our secret (0: a direct link), where this
    // link's datagrams go (the relay, or the other console once known), and when we last heard the other end by UDP
    // and it last said it hears us
    uint32_t token = 0;
    uint32_t relay_pair = 0;
    uint64_t relay_secret = 0;
    std::mutex udp_mutex;
    sockaddr_in udp_to{};
    std::atomic<bool> udp_route{false};
    std::atomic<int64_t> udp_heard{0}, udp_heard_by_peer{0};

    bool send(uint8_t type, const std::vector<uint8_t>& payload) {
        const std::vector<uint8_t> f = make_frame(type, payload);
        std::lock_guard lock(send_mutex);
        if (!open || !send_all(fd, f.data(), f.size())) {
            open = false;
            return false;
        }
        return true;
    }
    void close() {
        if (open.exchange(false)) ::shutdown(fd, SHUT_RDWR);
    }
};

// ---- the network ------------------------------------------------------------------------------------------------------

std::atomic<int> g_state{State_None};
std::atomic<os::SystemEventType*> g_state_event{nullptr};
std::atomic<int> g_disconnect_reason{DisconnectReason_None};

std::mutex g_mu;  // everything below
Info g_info{};    // the network this console is in (host: the one it made)
std::array<uint8_t, kCfgSize> g_config{};
std::array<uint8_t, 0x20> g_security{};  // SecurityParameter: data[16], session id[16]
uint32_t g_address = 0;                  // this console's address in it (host byte order)
uint8_t g_mac[6] = {};
std::vector<std::shared_ptr<Link>> g_links;  // host: its stations; station: the one link to the host
std::atomic<uint64_t> g_generation{0};       // a new network (or none): threads of an older one stop
std::vector<std::shared_ptr<Link>> g_server_conns;  // host: the HOST connections to the hub servers

// The last search's hubs: where each one was found
struct Found {
    Info info;
    int server = -1;  // index in hub_servers(); -1: a direct host
    uint64_t hub = 0;
    Endpoint direct;
    uint16_t protocol = kLinkProtocol, version = kLinkVersion;  // (an older build's hub: kLinkProtocolV1, kLinkVersionV1)
};
std::vector<Found> g_found;

void signal_change() {
    if (os::SystemEventType* e = g_state_event.load()) nnsdk::signal_system_event(e);
}

void set_state(State s) {
    if (g_state.exchange(s) == s) return;
    signal_change();
}

bool initialized() { return g_state.load() != State_None; }

uint32_t node_address(const Info& info, int node) { return get32(info.data() + kNiNodes + node * kNodeSize + kNodeAddr); }

uint32_t subnet_of(const uint8_t* session) { return 0xA9FE0000u | uint32_t{1u + session[0] % 254u} << 8; }

// The helper that delivers other players' datagrams to the game's sockets (loopback)
int g_helper = -1;
std::atomic<uint16_t> g_helper_port{0};

void ensure_helper() {
    if (g_helper >= 0) return;
    g_helper = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (g_helper < 0 || ::bind(g_helper, reinterpret_cast<sockaddr*>(&in), sizeof in) != 0) {
        printf("[ldn] no loopback helper (%s): the game won't get other players' packets\n", strerror(errno));
        return;
    }
    socklen_t len = sizeof in;
    getsockname(g_helper, reinterpret_cast<sockaddr*>(&in), &len);
    g_helper_port = ntohs(in.sin_port);
}

void deliver(uint32_t from, uint16_t from_port, uint16_t to_port, const uint8_t* data, size_t size) {
    if (g_helper < 0 || size > 65000) return;
    std::vector<uint8_t> d(nnsdk::ldn_net::kDeliverHeader + size);
    memcpy(d.data(), nnsdk::ldn_net::kDeliverMagic, 4);
    const uint32_t from_n = htonl(from);
    const uint16_t port_n = htons(from_port);
    memcpy(d.data() + 4, &from_n, 4);
    memcpy(d.data() + 8, &port_n, 2);
    memcpy(d.data() + nnsdk::ldn_net::kDeliverHeader, data, size);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(nnsdk::ldn_net::real_port(to_port));
    ::sendto(g_helper, d.data(), d.size(), MSG_NOSIGNAL, reinterpret_cast<sockaddr*>(&to), sizeof to);
}

std::vector<uint8_t> data_frame(uint32_t from, uint16_t from_port, uint32_t to, uint16_t to_port, const void* p, size_t n) {
    std::vector<uint8_t> f;
    add32(f, from), add16(f, from_port), add32(f, to), add16(f, to_port);
    const auto* b = static_cast<const uint8_t*>(p);
    f.insert(f.end(), b, b + n);
    return f;
}

bool is_broadcast(uint32_t a) { return a == 0xFFFFFFFFu || (a & 0xFF) == 0xFF; }

// ---- game packets by UDP ---------------------------------------------------------------------------------------------
//
// Pia (the game's network library) is made for datagrams: over the TCP link one lost packet holds up everything behind
// it until it's sent again, a hitch for every player. So the game's packets go as UDP datagrams when those get
// through: straight to the host's hub port (UDP as well as TCP) on a direct link, or through the hub server's UDP
// relay on a spliced one. Each end says hello on each link every 2 s, which also keeps NAT mappings open, and tells
// in it whether it hears the other end. A link uses UDP while both ends have heard each other in the last 6 s;
// otherwise, and for a packet too big for one datagram on a phone network, the TCP link carries it as before.
// Datagram: "MHSU", u32 token (the station's, from WELCOME), u8 kind, then the hello's u8 "I hear you" or the same
// bytes as a DATA frame. Through the relay: "MHGR", u32 pair, u64 secret in front (the server takes it off).

constexpr uint8_t kUdpMagic[4] = {'M', 'H', 'R', 'U'};
constexpr size_t kUdpHeader = 9;
constexpr uint8_t kUdpData = 0, kUdpHello = 1;
constexpr size_t kUdpMaxGameBytes = 1300;  // (with the headers, under the smaller MTUs of mobile networks)
constexpr int64_t kUdpHelloMs = 2000, kUdpSilenceMs = 6000;

std::atomic<int> g_udp{-1};  // this console's UDP socket while in a network (its thread closes it)

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool udp_usable(const Link& l) {
    const int64_t now = now_ms();
    return l.udp_route && now - l.udp_heard.load() < kUdpSilenceMs && now - l.udp_heard_by_peer.load() < kUdpSilenceMs;
}

bool udp_send(Link& l, uint8_t kind, const uint8_t* body, size_t size) {
    const int fd = g_udp.load();
    if (fd < 0 || !l.udp_route || !l.open) return false;
    std::vector<uint8_t> d;
    d.reserve(16 + kUdpHeader + size);
    if (l.relay_pair) {
        d = {'M', 'H', 'G', 'R'};
        add32(d, l.relay_pair);
        add64(d, l.relay_secret);
    }
    d.insert(d.end(), kUdpMagic, kUdpMagic + 4);
    add32(d, l.token);
    d.push_back(kind);
    d.insert(d.end(), body, body + size);
    sockaddr_in to;
    {
        std::lock_guard lock(l.udp_mutex);
        to = l.udp_to;
    }
    return ::sendto(fd, d.data(), d.size(), MSG_NOSIGNAL | MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&to), sizeof to) ==
           static_cast<ssize_t>(d.size());
}

// A DATA frame's bytes to the other end: by UDP when it's working, else down the link
void send_data(Link& l, const std::vector<uint8_t>& f) {
    if (f.size() <= kDataHeader + kUdpMaxGameBytes && udp_usable(l) && udp_send(l, kUdpData, f.data(), f.size())) return;
    l.send(kData, f);
}

// Where the other end of a TCP connection is (the hub server, or the other console): its UDP port is the same number
bool peer_of(int fd, sockaddr_in* out) {
    socklen_t len = sizeof *out;
    return getpeername(fd, reinterpret_cast<sockaddr*>(out), &len) == 0 && out->sin_family == AF_INET;
}

void set_udp_route(Link& l, const sockaddr_in& to) {
    std::lock_guard lock(l.udp_mutex);
    l.udp_to = to;
    l.udp_route = true;
}

int open_udp(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    // (the last network's socket may still be closing: its thread lets go within 200 ms)
    for (int tries = 0; ::bind(fd, reinterpret_cast<sockaddr*>(&in), sizeof in) != 0; tries++) {
        if (errno != EADDRINUSE || tries == 10) {
            ::close(fd);
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return fd;
}

void host_route(const std::shared_ptr<Link>& source, uint32_t from, uint16_t from_port, uint32_t to, uint16_t to_port,
                const uint8_t* data, size_t size);

// The network's UDP: hellos out, datagrams in. Ends with the network, and closes the socket then.
void udp_loop(int fd, uint64_t generation, bool host) {
    std::vector<uint8_t> buf(65536);
    int64_t next_hello = 0;
    while (g_generation == generation) {
        const int64_t now = now_ms();
        if (now >= next_hello) {
            next_hello = now + kUdpHelloMs;
            std::vector<std::shared_ptr<Link>> links;
            {
                std::lock_guard lock(g_mu);
                links = g_links;
            }
            for (auto& l : links) {
                const uint8_t hearing = now - l->udp_heard.load() < kUdpSilenceMs ? 1 : 0;
                udp_send(*l, kUdpHello, &hearing, 1);
            }
        }
        pollfd pf{fd, POLLIN, 0};
        if (poll(&pf, 1, 200) != 1) continue;
        sockaddr_in from{};
        socklen_t len = sizeof from;
        const ssize_t n = ::recvfrom(fd, buf.data(), buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n < static_cast<ssize_t>(kUdpHeader) || memcmp(buf.data(), kUdpMagic, 4) != 0) continue;
        const uint32_t token = get32(buf.data() + 4);
        const uint8_t kind = buf[8];
        std::shared_ptr<Link> link;
        {
            std::lock_guard lock(g_mu);
            for (auto& l : g_links)
                if (l->token == token && l->open) link = l;
        }
        if (!link) continue;
        // (a direct station's datagrams tell the host where it is, as its NAT shows it; relayed ones come from the server)
        if (host && !link->relay_pair) set_udp_route(*link, from);
        link->udp_heard = now_ms();
        const uint8_t* p = buf.data() + kUdpHeader;
        const size_t size = static_cast<size_t>(n) - kUdpHeader;
        if (kind == kUdpHello) {
            if (size >= 1 && p[0]) link->udp_heard_by_peer = now_ms();
            continue;
        }
        if (kind != kUdpData || size < kDataHeader) continue;
        if (host)
            host_route(link, link->address, get16(p + 4), get32(p + 6), get16(p + 10), p + kDataHeader, size - kDataHeader);
        else
            deliver(get32(p), get16(p + 4), get16(p + 10), p + kDataHeader, size - kDataHeader);
    }
    ::close(fd);
}

void start_udp(uint16_t port, uint64_t generation, bool host) {
    int fd = port ? open_udp(port) : -1;
    if (fd < 0) fd = open_udp(0);  // (relayed datagrams need no particular port)
    if (fd < 0) {
        printf("[ldn] no UDP socket (%s): the game's packets go by the link\n", strerror(errno));
        return;
    }
    g_udp = fd;
    std::thread(udp_loop, fd, generation, host).detach();
}

// ---- host ------------------------------------------------------------------------------------------------------------

void update_servers() {
    std::vector<std::shared_ptr<Link>> conns;
    Info info;
    {
        std::lock_guard lock(g_mu);
        conns = g_server_conns;
        info = g_info;
    }
    const std::vector<uint8_t> body(info.begin(), info.end());
    for (auto& c : conns) c->send(kUpdate, body);
}

void broadcast_info() {
    std::vector<std::shared_ptr<Link>> links;
    std::vector<uint8_t> body;
    {
        std::lock_guard lock(g_mu);
        links = g_links;
        body.assign(g_info.begin(), g_info.end());
    }
    for (auto& l : links) l->send(kInfoFrame, body);
    update_servers();
    signal_change();
}

// A datagram that reached the host, from its own game (from == the host's address) or a station: delivered and passed on
void host_route(const std::shared_ptr<Link>& source, uint32_t from, uint16_t from_port, uint32_t to, uint16_t to_port,
                const uint8_t* data, size_t size) {
    const bool broadcast = is_broadcast(to);
    uint32_t self;
    std::vector<std::shared_ptr<Link>> links;
    {
        std::lock_guard lock(g_mu);
        self = g_address;
        links = g_links;
    }
    if ((broadcast || to == self) && source) deliver(from, from_port, to_port, data, size);
    if (!broadcast && to == self) return;
    const std::vector<uint8_t> f = data_frame(from, from_port, to, to_port, data, size);
    for (auto& l : links)
        if (l != source && (broadcast || l->address == to)) send_data(*l, f);
}

void host_drop(const std::shared_ptr<Link>& link) {
    link->close();
    bool changed = false;
    {
        std::lock_guard lock(g_mu);
        auto it = std::find(g_links.begin(), g_links.end(), link);
        if (it != g_links.end()) {
            g_links.erase(it);
            if (link->node > 0) {
                uint8_t* n = g_info.data() + kNiNodes + link->node * kNodeSize;
                memset(n, 0, kNodeSize);
                g_info[kNiNodeCount] = static_cast<uint8_t>(std::max(1, g_info[kNiNodeCount] - 1));
                changed = true;
            }
        }
    }
    ::close(link->fd);
    if (changed) {
        printf("[ldn] player %d left (%s)\n", link->node, link->why);
        broadcast_info();
    }
}

// A station's connection to the host (direct or spliced by a server): its hello, a place in the network, then its packets
void host_serve(int fd, uint64_t generation, uint32_t relay_pair, uint64_t relay_secret) {
    auto link = std::make_shared<Link>();
    link->fd = fd;
    do link->token = static_cast<uint32_t>(random64());
    while (!link->token);
    uint8_t type = 0;
    std::vector<uint8_t> p;
    if (!read_frame(fd, &type, &p, kMaxLinkFrame, kAnswerTimeoutMs) || type != kHello || p.size() < 11 + kNameSize ||
        (get16(p.data()) != kLinkVersion && get16(p.data()) != kLinkVersionV1)) {
        if (type == kHello) link->send(kReject, {4, 0, 0, 0});
        ::close(fd);
        return;
    }
    link->version = get16(p.data());
    sockaddr_in peer{};
    if (relay_pair && link->version >= kLinkVersion && peer_of(fd, &peer)) {  // (spliced by a server with a UDP relay)
        link->relay_pair = relay_pair;
        link->relay_secret = relay_secret;
        set_udp_route(*link, peer);
    }
    const bool query = p[4] != 0;
    if (query) {  // a search: the network, then goodbye
        Info info;
        {
            std::lock_guard lock(g_mu);
            info = g_info;
        }
        link->send(kInfoFrame, std::vector<uint8_t>(info.begin(), info.end()));
        ::close(fd);
        return;
    }
    {
        std::lock_guard lock(g_mu);
        if (g_generation != generation || g_state != State_AccessPointCreated) {
            ::close(fd);
            return;
        }
        const int max = std::min<int>(g_info[kNiNodeMax], kMaxNodes);
        for (int n = 1; n < max; n++)
            if (!g_info[kNiNodes + n * kNodeSize + kNodeConnected]) {
                link->node = n;
                break;
            }
        if (link->node > 0) {
            uint8_t* node = g_info.data() + kNiNodes + link->node * kNodeSize;
            memset(node, 0, kNodeSize);
            link->address = (g_address & 0xFFFFFF00u) | static_cast<uint32_t>(link->node + 1);
            put32(node + kNodeAddr, link->address);
            memcpy(node + kNodeMac, p.data() + 5, 6);
            node[kNodeId] = static_cast<uint8_t>(link->node);
            node[kNodeConnected] = 1;
            memcpy(node + kNodeName, p.data() + 11, kNameSize - 1);
            put16(node + kNodeLcv, get16(p.data() + 2));
            g_info[kNiNodeCount] = static_cast<uint8_t>(g_info[kNiNodeCount] + 1);
            g_links.push_back(link);
        }
    }
    if (link->node < 0) {
        link->send(kReject, {3, 0, 0, 0});
        ::close(fd);
        return;
    }
    std::vector<uint8_t> welcome;
    welcome.push_back(static_cast<uint8_t>(link->node));
    add32(welcome, link->address);
    {
        std::lock_guard lock(g_mu);
        welcome.insert(welcome.end(), g_info.begin(), g_info.end());
    }
    if (link->version >= kLinkVersion) add32(welcome, link->token);  // (an older station wants it without)
    link->send(kWelcome, welcome);
    printf("[ldn] player %d joined (%u.%u.%u.%u)%s\n", link->node, link->address >> 24, link->address >> 16 & 255,
           link->address >> 8 & 255, link->address & 255, link->version < kLinkVersion ? ", an older build: TCP only" : "");
    broadcast_info();
    int64_t last_ping = now_ms(), last_heard = now_ms();
    link->why = "the network closed";
    while (g_generation == generation && link->open) {
        if (now_ms() - last_ping > kLinkPingMs) {
            link->send(kLinkPing, {});
            last_ping = now_ms();
        }
        pollfd pf{fd, POLLIN, 0};
        if (poll(&pf, 1, 1000) == 0) {
            if (now_ms() - last_heard > kLinkSilenceMs) {
                link->why = "nothing heard for 30 s";
                break;
            }
            continue;
        }
        if (!read_frame(fd, &type, &p, kMaxLinkFrame, static_cast<int>(kLinkSilenceMs))) {
            link->why = "the connection closed";
            break;
        }
        last_heard = now_ms();
        if (type == kData && p.size() >= kDataHeader)
            host_route(link, link->address, get16(p.data() + 4), get32(p.data() + 6), get16(p.data() + 10),
                       p.data() + kDataHeader, p.size() - kDataHeader);
        else if (type == kBye) {
            link->why = "it left";
            break;
        }
    }
    host_drop(link);
}

// The host's listing on one hub server: HOST, then tickets for players who join (ATTACH opens their link)
void host_on_server(Endpoint server, uint64_t generation, uint16_t first_protocol) {
    const std::array<uint8_t, 16> room = room_of_key();
    // (a server that turns kLinkProtocol away is listed on under kLinkProtocolHub instead; kLinkProtocolV1's listing
    // just fails there as it did)
    bool hub_dialect = false;
    while (g_generation == generation) {
        const uint16_t protocol = first_protocol == kLinkProtocol && hub_dialect ? kLinkProtocolHub : first_protocol;
        const int fd = connect_to(server, kConnectTimeoutMs);
        if (fd >= 0) {
            auto conn = std::make_shared<Link>();
            conn->fd = fd;
            std::vector<uint8_t> body = server_header(room, protocol);
            {
                std::lock_guard lock(g_mu);
                body.insert(body.end(), g_info.begin(), g_info.end());
            }
            if (protocol == kLinkProtocolHub) body.insert(body.end(), 8, 0);  // (no session code: a hub of 4 or more may carry one)
            uint8_t type = 0;
            std::vector<uint8_t> p;
            if (conn->send(kHost, body) && read_frame(fd, &type, &p, kMaxServerFrame, kAnswerTimeoutMs) &&
                type == kHosted && p.size() >= 8) {
                printf("[ldn] hub listed on %s (id %016llx)%s\n", server.host.c_str(),
                       static_cast<unsigned long long>(get64(p.data())), protocol == kLinkProtocolV1    ? " for older builds"
                                                        : protocol == kLinkProtocolHub ? " (link protocol 0x53)" : "");
                {
                    std::lock_guard lock(g_mu);
                    g_server_conns.push_back(conn);
                }
                update_servers();  // (players may have joined meanwhile)
                auto last_ping = std::chrono::steady_clock::now();
                while (g_generation == generation && conn->open) {
                    if (std::chrono::steady_clock::now() - last_ping > std::chrono::seconds(15)) {
                        conn->send(kPing, {});
                        last_ping = std::chrono::steady_clock::now();
                    }
                    pollfd pf{fd, POLLIN, 0};
                    if (poll(&pf, 1, 1000) == 0) continue;
                    if (!read_frame(fd, &type, &p, kMaxServerFrame, 5000)) break;
                    if (type == kIncoming && p.size() >= 8) {
                        const uint64_t ticket = get64(p.data());
                        std::thread([server, room, ticket, generation, protocol] {
                            const int afd = connect_to(server, kConnectTimeoutMs);
                            if (afd < 0) return;
                            std::vector<uint8_t> req = server_header(room, protocol);
                            add64(req, ticket);
                            const std::vector<uint8_t> f = make_frame(kAttach, req);
                            uint8_t t;
                            std::vector<uint8_t> a;
                            if (!send_all(afd, f.data(), f.size()) || !read_frame(afd, &t, &a, kMaxServerFrame, kAnswerTimeoutMs) ||
                                t != kSpliced) {
                                ::close(afd);
                                return;
                            }
                            host_serve(afd, generation, a.size() >= 12 ? get32(a.data()) : 0, a.size() >= 12 ? get64(a.data() + 4) : 0);
                        }).detach();
                    }
                }
                std::lock_guard lock(g_mu);
                g_server_conns.erase(std::remove(g_server_conns.begin(), g_server_conns.end(), conn), g_server_conns.end());
            } else if (first_protocol == kLinkProtocol && refused_version(type, p)) {
                // (the other way round too: a server that stopped turning it away, or one that turns both away, is tried again)
                hub_dialect = !hub_dialect;
                printf("[ldn] %s turned link protocol %#x away: listing %s\n", server.host.c_str(), protocol,
                       hub_dialect ? "under 0x53 (a newer hub server)" : "under the usual one");
                if (hub_dialect) {  // (listed again at once, not 10 s later)
                    conn->close();
                    ::close(fd);
                    continue;
                }
            } else if (type == kError && p.size() >= 4 && protocol == kLinkProtocol) {
                printf("[ldn] %s didn't list the hub (error %u)\n", server.host.c_str(), get32(p.data()));
            }
            conn->close();
            ::close(fd);
        }
        for (int i = 0; i < 100 && g_generation == generation; i++)  // 10 s, then again
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

int g_listen = -1;

void host_listen(uint64_t generation) {
    while (g_generation == generation) {
        pollfd pf{g_listen, POLLIN, 0};
        if (poll(&pf, 1, 500) != 1) continue;
        const int fd = ::accept4(g_listen, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        std::thread(host_serve, fd, generation, 0u, uint64_t{0}).detach();
    }
}

// Answers the probes of phones on the same network looking for hubs (see the top): its TCP port, to the ones that
// share its matchmaking key
void host_discovery(uint64_t generation, uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in in{};
    in.sin_family = AF_INET;
    in.sin_port = htons(kDiscoveryPort);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&in), sizeof in) != 0) {
        printf("[ldn] can't take UDP port %u (%s): phones nearby won't find this hub by themselves\n", kDiscoveryPort,
               strerror(errno));
        ::close(fd);
        return;
    }
    const std::array<uint8_t, 16> room = room_of_key();
    while (g_generation == generation) {
        pollfd pf{fd, POLLIN, 0};
        if (poll(&pf, 1, 500) != 1) continue;
        uint8_t probe[22];
        sockaddr_in from{};
        socklen_t len = sizeof from;
        const ssize_t n = ::recvfrom(fd, probe, sizeof probe, 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n != sizeof probe || memcmp(probe, "MHSL", 4) != 0 || get16(probe + 4) != kLinkProtocol ||
            memcmp(probe + 6, room.data(), room.size()) != 0)
            continue;
        uint8_t answer[6] = {'M', 'H', 'R', 'H'};
        put16(answer + 4, port);
        ::sendto(fd, answer, sizeof answer, 0, reinterpret_cast<sockaddr*>(&from), len);
    }
    ::close(fd);
}

// The hosts on the phone's own networks (Wi-Fi, its hotspot, Ethernet) that answer a probe within kDiscoveryMs
std::vector<Endpoint> discover_lan(const std::array<uint8_t, 16>& room) {
    std::vector<Endpoint> out;
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return out;
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    uint8_t probe[22] = {'M', 'H', 'R', 'L'};
    put16(probe + 4, kLinkProtocol);
    memcpy(probe + 6, room.data(), room.size());
    std::vector<uint32_t> targets{INADDR_BROADCAST};  // (and each network's own broadcast address: some drop the first)
    if (ifaddrs* list = nullptr; getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP) && (i->ifa_flags & IFF_BROADCAST) &&
                !(i->ifa_flags & IFF_LOOPBACK) && i->ifa_broadaddr)
                targets.push_back(ntohl(reinterpret_cast<sockaddr_in*>(i->ifa_broadaddr)->sin_addr.s_addr));
        freeifaddrs(list);
    }
    for (uint32_t t : targets) {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(kDiscoveryPort);
        to.sin_addr.s_addr = htonl(t);
        ::sendto(fd, probe, sizeof probe, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(kDiscoveryMs);
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        if (left <= 0) break;
        pollfd pf{fd, POLLIN, 0};
        if (poll(&pf, 1, static_cast<int>(left)) != 1) break;
        uint8_t answer[6];
        sockaddr_in from{};
        socklen_t len = sizeof from;
        if (::recvfrom(fd, answer, sizeof answer, 0, reinterpret_cast<sockaddr*>(&from), &len) != sizeof answer ||
            memcmp(answer, "MHSH", 4) != 0 || !get16(answer + 4))
            continue;
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        Endpoint e{ip, get16(answer + 4)};
        if (std::none_of(out.begin(), out.end(), [&](const Endpoint& o) { return o.host == e.host && o.port == e.port; }))
            out.push_back(e);
    }
    ::close(fd);
    return out;
}

// ---- station ---------------------------------------------------------------------------------------------------------

void station_run(std::shared_ptr<Link> link, uint64_t generation) {
    uint8_t type;
    std::vector<uint8_t> p;
    int reason = DisconnectReason_SignalLost;
    const char* why = "a send failed";
    int64_t last_ping = now_ms(), last_heard = now_ms();
    while (g_generation == generation && link->open) {
        if (now_ms() - last_ping > kLinkPingMs) {
            link->send(kLinkPing, {});
            last_ping = now_ms();
        }
        pollfd pf{link->fd, POLLIN, 0};
        if (poll(&pf, 1, 1000) == 0) {
            if (link->version >= kLinkVersion && now_ms() - last_heard > kLinkSilenceMs) {  // (an older host never pings)
                why = "nothing heard for 30 s";
                break;
            }
            continue;
        }
        if (!read_frame(link->fd, &type, &p, kMaxLinkFrame, static_cast<int>(kLinkSilenceMs))) {
            why = "the connection closed";
            break;
        }
        last_heard = now_ms();
        if (type == kData && p.size() >= kDataHeader) {
            deliver(get32(p.data()), get16(p.data() + 4), get16(p.data() + 10), p.data() + kDataHeader,
                    p.size() - kDataHeader);
        } else if (type == kInfoFrame && p.size() == kInfoSize) {
            {
                std::lock_guard lock(g_mu);
                memcpy(g_info.data(), p.data(), kInfoSize);
            }
            signal_change();
        } else if (type == kBye) {
            reason = DisconnectReason_DestroyedByUser;
            break;
        }
    }
    link->close();
    ::close(link->fd);
    std::lock_guard lock(g_mu);
    if (g_generation != generation) return;
    g_links.clear();
    g_address = 0;
    g_disconnect_reason = reason;
    printf("[ldn] disconnected from the host (%s)\n",
           reason == DisconnectReason_DestroyedByUser ? "it closed the network" : why);
    set_state(State_Station);
}

// Hello, welcome: the station's place in the network
bool station_join(int fd, const UserConfig& user, uint16_t lcv, bool direct, uint32_t relay_pair, uint64_t relay_secret,
                  uint16_t version) {
    std::vector<uint8_t> hello;
    add16(hello, version);
    add16(hello, lcv);
    hello.push_back(0);
    hello.insert(hello.end(), g_mac, g_mac + 6);
    const auto* name = reinterpret_cast<const uint8_t*>(&user);
    hello.insert(hello.end(), name, name + kNameSize);
    const std::vector<uint8_t> f = make_frame(kHello, hello);
    uint8_t type;
    std::vector<uint8_t> p;
    if (!send_all(fd, f.data(), f.size()) || !read_frame(fd, &type, &p, kMaxLinkFrame, kAnswerTimeoutMs)) return false;
    if (type == kReject) {
        printf("[ldn] the host turned us away (%u)\n", p.size() >= 4 ? get32(p.data()) : 0);
        return false;
    }
    const bool older = version < kLinkVersion;  // (an older host: no token, no UDP)
    if (type != kWelcome || p.size() < (older ? 5 : 9) + kInfoSize) return false;
    const uint64_t generation = ++g_generation;
    auto link = std::make_shared<Link>();
    link->fd = fd;
    link->version = version;
    if (!older) {
        link->token = get32(p.data() + 5 + kInfoSize);
        link->relay_pair = relay_pair;
        link->relay_secret = relay_secret;
        sockaddr_in peer{};
        // (the relay, or the host's own hub port; a server without the relay only splices the TCP connection)
        if ((direct || relay_pair) && peer_of(fd, &peer)) set_udp_route(*link, peer);
    }
    {
        std::lock_guard lock(g_mu);
        g_address = get32(p.data() + 1);
        memcpy(g_info.data(), p.data() + 5, kInfoSize);
        g_links = {link};
        g_disconnect_reason = DisconnectReason_None;
    }
    ensure_helper();
    start_udp(0, generation, false);
    printf("[ldn] in the network as player %u (%u.%u.%u.%u)%s\n", p[0], g_address >> 24, g_address >> 16 & 255,
           g_address >> 8 & 255, g_address & 255,
           older ? ", an older build's hub: TCP only" : relay_pair ? ", UDP through the hub server" : "");
    std::thread(station_run, link, generation).detach();
    return true;
}

// ---- search ----------------------------------------------------------------------------------------------------------

std::vector<Found> list_server(int index, const Endpoint& server, const std::array<uint8_t, 16>& room, uint16_t protocol,
                               bool* refused = nullptr) {
    std::vector<Found> out;
    const int fd = connect_to(server, kConnectTimeoutMs);
    if (fd < 0) return out;
    const std::vector<uint8_t> f = make_frame(kList, server_header(room, protocol));
    uint8_t type = 0;
    std::vector<uint8_t> p;
    if (send_all(fd, f.data(), f.size()) && read_frame(fd, &type, &p, kMaxServerFrame, kAnswerTimeoutMs)) {
        if ((type == kHubs || type == kHubs4) && p.size() >= 4) {
            // HUBS: id, NetworkInfo. HUBS4 (a newer server, for a protocol of 4 or more): id, u16 the hub's link protocol,
            // code[8], NetworkInfo. (A hub is joined under the protocol it was searched for under.)
            const size_t entry = 8 + (type == kHubs4 ? 2 + 8 : 0) + kInfoSize;
            const uint32_t count = get32(p.data());
            for (uint32_t i = 0; i < count && 4 + (i + 1) * entry <= p.size(); i++) {
                const uint8_t* e = p.data() + 4 + i * entry;
                Found h;
                h.server = index;
                h.protocol = protocol;
                h.version = protocol == kLinkProtocolV1 ? kLinkVersionV1 : kLinkVersion;
                h.hub = get64(e);
                memcpy(h.info.data(), e + entry - kInfoSize, kInfoSize);
                out.push_back(h);
            }
        } else if (refused && refused_version(type, p)) {
            *refused = true;
        }
    }
    ::close(fd);
    return out;
}

std::vector<Found> query_host(const Endpoint& host) {
    std::vector<Found> out;
    for (uint16_t version : {kLinkVersion, kLinkVersionV1}) {  // (an older host turns the newer hello away)
        const int fd = connect_to(host, 2500);
        if (fd < 0) return out;
        std::vector<uint8_t> hello;
        add16(hello, version);
        add16(hello, 0);
        hello.push_back(1);
        hello.insert(hello.end(), 6 + kNameSize, 0);
        const std::vector<uint8_t> f = make_frame(kHello, hello);
        uint8_t type = 0;
        std::vector<uint8_t> p;
        const bool answered = send_all(fd, f.data(), f.size()) && read_frame(fd, &type, &p, kMaxLinkFrame, 3000);
        ::close(fd);
        if (answered && type == kInfoFrame && p.size() == kInfoSize) {
            Found h;
            memcpy(h.info.data(), p.data(), kInfoSize);
            h.direct = host;
            h.version = version;
            out.push_back(h);
            return out;
        }
        if (!answered || type != kReject) return out;
    }
    return out;
}

bool matches(const Info& info, const ScanFilter& filter_ref) {
    const auto* f = reinterpret_cast<const uint8_t*>(&filter_ref);
    const uint32_t flags = get32(f + kFilterFlags);
    if ((flags & kFilterLocalId) && get64(f) != get64(info.data() + kNiLocalId)) return false;
    if ((flags & kFilterScene) && get16(f + kNiSceneId) != get16(info.data() + kNiSceneId)) return false;
    if ((flags & kFilterSession) && memcmp(f + kFilterSessionId, info.data() + kNiSessionId, 16) != 0) return false;
    if ((flags & kFilterNetworkType) && (get32(f + kFilterNetType) & info[kNiNetType]) == 0) return false;
    if ((flags & kFilterMac) && memcmp(f + kFilterBssid, info.data() + kNiBssid, 6) != 0) return false;
    if ((flags & kFilterSsidFlag) &&
        (f[kFilterSsidLen] != info[kNiSsidLen] || memcmp(f + kFilterSsid, info.data() + kNiSsid, f[kFilterSsidLen]) != 0))
        return false;
    return true;
}

Result scan(NetworkInfo* out, int* count, int max, const ScanFilter& filter) {
    if (!initialized()) return kResultBadState;
    const std::vector<Endpoint> servers = hub_servers();
    const std::vector<Endpoint> hosts = search_hosts();
    const std::array<uint8_t, 16> room = room_of_key();
    // (this version's hubs first: a newer host is also listed for older builds, and the duplicate is dropped below.) Slots:
    // [0, n) kLinkProtocol, [n, 2n) kLinkProtocolV1, [2n, 3n) kLinkProtocolHub (only for a server that turned kLinkProtocol
    // away), then the direct hosts
    const size_t n_servers = servers.size();
    std::vector<std::vector<Found>> results(3 * n_servers + hosts.size() + 1);  // (the last: the ones found nearby)
    std::vector<std::thread> threads;
    for (size_t i = 0; i < n_servers; i++) {
        threads.emplace_back([&, i] {
            bool refused = false;
            results[i] = list_server(static_cast<int>(i), servers[i], room, kLinkProtocol, &refused);
            if (refused) results[2 * n_servers + i] = list_server(static_cast<int>(i), servers[i], room, kLinkProtocolHub);
        });
        threads.emplace_back(
            [&, i] { results[n_servers + i] = list_server(static_cast<int>(i), servers[i], room, kLinkProtocolV1); });
    }
    for (size_t i = 0; i < hosts.size(); i++)
        threads.emplace_back([&, i] { results[3 * n_servers + i] = query_host(hosts[i]); });
    size_t nearby = 0;
    threads.emplace_back([&] {
        std::vector<Endpoint> found = discover_lan(room);
        std::erase_if(found, [&](const Endpoint& e) {  // (the ones typed in are asked already)
            return std::any_of(hosts.begin(), hosts.end(), [&](const Endpoint& h) { return h.host == e.host && h.port == e.port; });
        });
        nearby = found.size();
        std::vector<std::thread> queries;
        std::vector<std::vector<Found>> answers(found.size());
        for (size_t i = 0; i < found.size(); i++) queries.emplace_back([&, i] { answers[i] = query_host(found[i]); });
        for (auto& q : queries) q.join();
        for (auto& a : answers) results.back().insert(results.back().end(), a.begin(), a.end());
    });
    for (auto& t : threads) t.join();
    std::vector<Found> all;
    for (auto& r : results)
        for (Found& h : r) {
            if (!matches(h.info, filter)) continue;
            // (the same hub on two servers: once)
            const bool dup = std::any_of(all.begin(), all.end(), [&](const Found& o) {
                return memcmp(o.info.data() + kNiSessionId, h.info.data() + kNiSessionId, 16) == 0;
            });
            if (!dup) all.push_back(h);
        }
    int n = 0;
    for (const Found& h : all) {
        if (n >= max) break;
        memcpy(reinterpret_cast<uint8_t*>(out) + n * kInfoSize, h.info.data(), kInfoSize);
        n++;
    }
    *count = n;
    {
        std::lock_guard lock(g_mu);
        g_found = std::move(all);
    }
    static int logged = 0;
    if (logged++ < 20)
        printf("[ldn] search: %d hubs (%zu servers, %zu direct hosts, %zu found nearby)\n", n, servers.size(), hosts.size(),
               nearby);
    return ResultSuccess;
}

Result connect(const uint8_t* session, const UserConfig& user, uint16_t lcv) {
    if (g_state.load() != State_Station) return kResultBadState;
    Found target;
    bool known = false;
    {
        std::lock_guard lock(g_mu);
        for (const Found& h : g_found)
            if (memcmp(h.info.data() + kNiSessionId, session, 16) == 0) target = h, known = true;
    }
    if (!known) {
        printf("[ldn] join: that hub isn't in the last search\n");
        return kResultConnectionFailed;
    }
    int fd = -1;
    uint32_t relay_pair = 0;
    uint64_t relay_secret = 0;
    if (target.server >= 0) {
        const std::vector<Endpoint> servers = hub_servers();
        if (target.server >= static_cast<int>(servers.size())) return kResultConnectionFailed;
        fd = connect_to(servers[target.server], kConnectTimeoutMs);
        if (fd < 0) return kResultConnectionFailed;
        std::vector<uint8_t> req = server_header(room_of_key(), target.protocol);
        add64(req, target.hub);
        const std::vector<uint8_t> f = make_frame(kJoin, req);
        uint8_t type = 0;
        std::vector<uint8_t> p;
        if (!send_all(fd, f.data(), f.size()) || !read_frame(fd, &type, &p, kMaxServerFrame, 15000) || type != kSpliced) {
            printf("[ldn] join: the server didn't connect us (%s)\n",
                   type == kError && p.size() >= 4 ? (get32(p.data()) == 2 ? "the host didn't answer" : "error") : "no answer");
            ::close(fd);
            return kResultConnectionFailed;
        }
        if (p.size() >= 12) relay_pair = get32(p.data()), relay_secret = get64(p.data() + 4);
    } else {
        fd = connect_to(target.direct, kConnectTimeoutMs);
        if (fd < 0) return kResultConnectionFailed;
    }
    if (!station_join(fd, user, lcv, target.server < 0, relay_pair, relay_secret, target.version)) {
        ::close(fd);
        return kResultConnectionFailed;
    }
    set_state(State_StationConnected);
    return ResultSuccess;
}

// Leaves the network (host or station): threads of this one stop, links close
void leave(bool tell) {
    std::vector<std::shared_ptr<Link>> links, conns;
    {
        std::lock_guard lock(g_mu);
        ++g_generation;
        links.swap(g_links);
        conns.swap(g_server_conns);
        g_address = 0;
    }
    g_udp = -1;  // (its thread sees the new generation and closes it)
    for (auto& l : links) {
        if (tell) l->send(kBye, {3, 0, 0, 0});
        l->close();
    }
    for (auto& c : conns) c->close();
    if (g_listen >= 0) ::close(g_listen), g_listen = -1;
}

Result create(const NetworkConfig& config_ref, const SecurityConfig& security_ref, const uint8_t* parameter,
              const UserConfig& user) {
    if (g_state.load() != State_AccessPoint) return kResultBadState;
    const auto* cfg = reinterpret_cast<const uint8_t*>(&config_ref);
    const auto* sec = reinterpret_cast<const uint8_t*>(&security_ref);
    leave(false);
    uint64_t generation;
    {
        std::lock_guard lock(g_mu);
        generation = g_generation;
        memcpy(g_config.data(), cfg, kCfgSize);
        // (advertise data the game set before creating the network stays)
        uint8_t adv[2 + kAdvertiseDataSizeMax];
        memcpy(adv, g_info.data() + kNiAdvSize, sizeof adv);
        g_info.fill(0);
        memcpy(g_info.data() + kNiAdvSize, adv, sizeof adv);
        uint8_t* i = g_info.data();
        put64(i + kNiLocalId, get64(cfg + kCfgLocalId));
        put16(i + kNiSceneId, get16(cfg + kCfgSceneId));
        if (parameter) {
            memcpy(i + kNiSecParam, parameter, 16);
            memcpy(i + kNiSessionId, parameter + 16, 16);
        } else {
            for (int k = 0; k < 2; k++) put64(i + kNiSessionId + 8 * k, random64()), put64(i + kNiSecParam + 8 * k, random64());
        }
        memcpy(g_security.data(), i + kNiSecParam, 16);
        memcpy(g_security.data() + 16, i + kNiSessionId, 16);
        memcpy(i + kNiBssid, g_mac, 6);
        static const char hex[] = "0123456789abcdef";
        i[kNiSsidLen] = 32;
        for (int k = 0; k < 32; k++) i[kNiSsid + k] = static_cast<uint8_t>(hex[(i[kNiSessionId + k / 2] >> (k % 2 ? 0 : 4)) & 15]);
        put16(i + kNiChannel, get16(cfg + kCfgChannel) ? get16(cfg + kCfgChannel) : 6);
        i[kNiLinkLevel] = 3;
        i[kNiNetType] = 2;
        put16(i + kNiSecMode, get16(sec));
        i[kNiNodeMax] = static_cast<uint8_t>(std::clamp<int>(cfg[kCfgNodeMax], 1, kMaxNodes));
        i[kNiNodeCount] = 1;
        g_address = subnet_of(i + kNiSessionId) | 1;
        uint8_t* host = i + kNiNodes;
        put32(host + kNodeAddr, g_address);
        memcpy(host + kNodeMac, g_mac, 6);
        host[kNodeId] = 0;
        host[kNodeConnected] = 1;
        memcpy(host + kNodeName, &user, kNameSize - 1);
        put16(host + kNodeLcv, get16(cfg + kCfgLcv));
    }
    ensure_helper();
    const uint16_t port = listen_port();
    if (port) {
        g_listen = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        const int one = 1;
        setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in in{};
        in.sin_family = AF_INET;
        in.sin_port = htons(port);
        if (g_listen >= 0 && ::bind(g_listen, reinterpret_cast<sockaddr*>(&in), sizeof in) == 0 && ::listen(g_listen, 8) == 0) {
            std::thread(host_listen, generation).detach();
            std::thread(host_discovery, generation, port).detach();
        } else {
            printf("[ldn] can't listen on port %u (%s): direct joins off\n", port, strerror(errno));
            if (g_listen >= 0) ::close(g_listen), g_listen = -1;
        }
    }
    start_udp(g_listen >= 0 ? port : 0, generation, true);
    const std::vector<Endpoint> servers = hub_servers();
    for (const Endpoint& s : servers)
        for (uint16_t protocol : {kLinkProtocol, kLinkProtocolV1}) std::thread(host_on_server, s, generation, protocol).detach();
    printf("[ldn] network created (%u players at most; %zu hub servers, port %u)\n", g_info[kNiNodeMax], servers.size(), port);
    set_state(State_AccessPointCreated);
    return ResultSuccess;
}

void init_mac() {
    if (g_mac[0]) return;
    const uint64_t r = random64();
    g_mac[0] = 0x02;  // locally administered
    for (int k = 1; k < 6; k++) g_mac[k] = static_cast<uint8_t>(r >> (8 * k));
}

}  // namespace

Ipv4Address MakeIpv4Address(unsigned char a, unsigned char b, unsigned char c, unsigned char d) {
    return {uint32_t{a} << 24 | uint32_t{b} << 16 | uint32_t{c} << 8 | d};
}

Ipv4Address MakeBroadcastAddress(Ipv4Address address, SubnetMask mask) { return {address.raw | ~mask.raw}; }

Result Initialize() {
    init_mac();
    if (!initialized()) set_state(State_Initialized);
    return ResultSuccess;
}

void Finalize() {
    leave(true);
    g_state = State_None;
    g_state_event = nullptr;  // (the game destroys it afterwards)
}

State GetState() { return static_cast<State>(g_state.load()); }

void AttachStateChangeEvent(os::SystemEventType* event) { g_state_event = event; }

Result OpenAccessPoint() {
    if (!initialized()) return kResultBadState;
    set_state(State_AccessPoint);
    return ResultSuccess;
}

Result CloseAccessPoint() {
    const int s = g_state.load();
    if (s == State_AccessPoint || s == State_AccessPointCreated) {
        leave(true);
        set_state(State_Initialized);
    }
    return ResultSuccess;
}

Result OpenStation() {
    if (!initialized()) return kResultBadState;
    set_state(State_Station);
    return ResultSuccess;
}

Result CloseStation() {
    const int s = g_state.load();
    if (s == State_Station || s == State_StationConnected) {
        leave(true);
        set_state(State_Initialized);
    }
    return ResultSuccess;
}

Result CreateNetwork(const NetworkConfig& config, const SecurityConfig& security, const UserConfig& user) {
    return create(config, security, nullptr, user);
}

Result CreateNetworkPrivate(const NetworkConfig& config, const SecurityConfig& security, const SecurityParameter& parameter,
                            const UserConfig& user, int, const AddressEntry*) {
    return create(config, security, reinterpret_cast<const uint8_t*>(&parameter), user);
}

Result DestroyNetwork() {
    if (g_state.load() != State_AccessPointCreated) return ResultSuccess;
    leave(true);
    set_state(State_AccessPoint);
    return ResultSuccess;
}

Result SetAdvertiseData(const void* data, size_t size) {
    if (size > kAdvertiseDataSizeMax) return kResultAdvertiseDataTooLarge;
    {
        std::lock_guard lock(g_mu);
        put16(g_info.data() + kNiAdvSize, static_cast<uint16_t>(size));
        memset(g_info.data() + kNiAdv, 0, kAdvertiseDataSizeMax);
        if (size) memcpy(g_info.data() + kNiAdv, data, size);
    }
    if (g_state.load() == State_AccessPointCreated) broadcast_info();
    return ResultSuccess;
}

Result SetStationAcceptPolicy(AcceptPolicy policy) {
    std::lock_guard lock(g_mu);
    g_info[kNiAcceptPolicy] = static_cast<uint8_t>(policy);
    return ResultSuccess;
}

Result Reject(Ipv4Address address) {
    std::shared_ptr<Link> link;
    {
        std::lock_guard lock(g_mu);
        for (auto& l : g_links)
            if (l->address == address.raw) link = l;
    }
    if (link) {
        link->send(kBye, {1, 0, 0, 0});
        link->close();
    }
    return ResultSuccess;
}

Result Scan(NetworkInfo* out, int* count, int max, const ScanFilter& filter, int) { return scan(out, count, max, filter); }

Result ScanPrivate(NetworkInfo* out, int* count, int max, const ScanFilter& filter, int) {
    return scan(out, count, max, filter);
}

Result Connect(const NetworkInfo& info, const SecurityConfig&, const UserConfig& user, int lcv, ConnectOption) {
    return connect(reinterpret_cast<const uint8_t*>(&info) + kNiSessionId, user, static_cast<uint16_t>(lcv));
}

Result ConnectPrivate(const NetworkConfig&, const SecurityConfig&, const SecurityParameter& parameter,
                      const UserConfig& user, int lcv, ConnectOption) {
    return connect(reinterpret_cast<const uint8_t*>(&parameter) + 16, user, static_cast<uint16_t>(lcv));
}

Result Disconnect() {
    if (g_state.load() == State_StationConnected) {
        leave(true);
        g_disconnect_reason = DisconnectReason_User;
        set_state(State_Station);
    }
    return ResultSuccess;
}

DisconnectReason GetDisconnectReason() { return static_cast<DisconnectReason>(g_disconnect_reason.load()); }

Result GetIpv4Address(Ipv4Address* address, SubnetMask* mask) {
    std::lock_guard lock(g_mu);
    const int s = g_state.load();
    if ((s != State_AccessPointCreated && s != State_StationConnected) || !g_address) {
        address->raw = mask->raw = 0;
        return kResultBadState;
    }
    address->raw = g_address;
    mask->raw = 0xFFFFFF00u;
    return ResultSuccess;
}

Result GetNetworkInfo(NetworkInfo* out) {
    const int s = g_state.load();
    if (s != State_AccessPointCreated && s != State_StationConnected) return kResultBadState;
    std::lock_guard lock(g_mu);
    memcpy(out, g_info.data(), kInfoSize);
    return ResultSuccess;
}

Result GetNetworkConfig(NetworkConfig* out) {
    const int s = g_state.load();
    if (s != State_AccessPointCreated && s != State_StationConnected) return kResultBadState;
    std::lock_guard lock(g_mu);
    if (s == State_StationConnected) {  // (a station has no config of its own: the host's network's)
        uint8_t c[kCfgSize] = {};
        put64(c + kCfgLocalId, get64(g_info.data() + kNiLocalId));
        put16(c + kCfgSceneId, get16(g_info.data() + kNiSceneId));
        put16(c + kCfgChannel, get16(g_info.data() + kNiChannel));
        c[kCfgNodeMax] = g_info[kNiNodeMax];
        put16(c + kCfgLcv, get16(g_info.data() + kNiNodes + kNodeLcv));
        memcpy(out, c, kCfgSize);
    } else {
        memcpy(out, g_config.data(), kCfgSize);
    }
    return ResultSuccess;
}

Result GetSecurityParameter(SecurityParameter* out) {
    const int s = g_state.load();
    if (s != State_AccessPointCreated && s != State_StationConnected) return kResultBadState;
    std::lock_guard lock(g_mu);
    uint8_t p[0x20];
    memcpy(p, g_info.data() + kNiSecParam, 16);
    memcpy(p + 16, g_info.data() + kNiSessionId, 16);
    memcpy(out, p, sizeof p);
    return ResultSuccess;
}

}  // namespace nn::ldn

namespace nnsdk::ldn_net {

using namespace nn::ldn;

bool active() {
    const int s = g_state.load();
    return (s == State_AccessPointCreated || s == State_StationConnected) && g_address != 0;
}

uint32_t own_address() { return active() ? g_address : 0; }

bool in_network(uint32_t address) {
    if (!active()) return false;
    return address == 0xFFFFFFFFu || (address & 0xFFFF0000u) == 0xA9FE0000u;
}

uint16_t helper_port() { return g_helper_port.load(); }

namespace {
std::mutex g_ports_m;
std::vector<std::pair<uint16_t, uint16_t>> g_ports;  // (game, real)
}  // namespace

void map_port(uint16_t game, uint16_t real) {
    std::lock_guard lock(g_ports_m);
    g_ports.erase(std::remove_if(g_ports.begin(), g_ports.end(), [&](const auto& p) { return p.first == game; }),
                  g_ports.end());
    if (real && real != game) g_ports.emplace_back(game, real);
}

uint16_t real_port(uint16_t game) {
    std::lock_guard lock(g_ports_m);
    for (const auto& p : g_ports)
        if (p.first == game) return p.second;
    return game;
}

uint16_t game_port(uint16_t real) {
    std::lock_guard lock(g_ports_m);
    for (const auto& p : g_ports)
        if (p.second == real) return p.first;
    return real;
}

void send(uint16_t src_port, uint32_t dst, uint16_t dst_port, const void* data, size_t size) {
    if (!active() || size > kMaxLinkFrame - 64) return;
    const uint32_t self = g_address;
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (dst == self) {  // to itself
        deliver(self, src_port, dst_port, bytes, size);
        return;
    }
    if (g_state.load() == State_AccessPointCreated) {
        host_route(nullptr, self, src_port, dst, dst_port, bytes, size);
        return;
    }
    std::shared_ptr<Link> link;
    {
        std::lock_guard lock(g_mu);
        if (!g_links.empty()) link = g_links[0];
    }
    if (link) send_data(*link, data_frame(self, src_port, dst, dst_port, data, size));
}

}  // namespace nnsdk::ldn_net
