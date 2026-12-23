#include "peer/LanTransport.hpp"
#include "peer/Protocol.hpp"

#include "logging/logger.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <switch.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

namespace peer
{
namespace
{
constexpr const char *kMagic = "JKSV";

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

/// @brief Wire layout of the UDP discovery packet.
/// The port is stored in host byte order because both consoles use the same
/// architecture. The packet is sent as-is; see docs/PEER_PROTOCOL.md.
struct Beacon
{
    char magic[4];
    std::uint16_t tcp_port;
    char name[32];
};

/// @brief Logs a failed socket call with its errno. The worker's next line tells which step it broke.
void logSocketError(const char *what, int error)
{
    logger::log("[peer] %s failed: errno %d (%s)", what, error, std::strerror(error));
}

/// @brief Returns whether the errno of a failed connect means that nothing answered.
bool isUnreachable(int error)
{
    return error == ETIMEDOUT || error == EHOSTUNREACH || error == EHOSTDOWN || error == ENETUNREACH;
}

bool sendAllFd(int fd, const void *buf, std::size_t len)
{
    const char *p   = static_cast<const char *>(buf);
    std::size_t off = 0;
    while (off < len)
    {
        ssize_t n = send(fd, p + off, len - off, kSendFlags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
        {
            logSocketError("send", errno);
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}
} // namespace

LanTransport::~LanTransport() { shutdown(); }

bool LanTransport::initialize()
{
    // A peer can close the socket at any time. Ignore SIGPIPE so send() reports
    // EPIPE instead of terminating the process; MSG_NOSIGNAL is used when the
    // toolchain exposes it.
    signal(SIGPIPE, SIG_IGN);
    m_initialized = true;
    return true;
}

void LanTransport::shutdown()
{
    disconnect();
    if (m_listen_fd >= 0)
    {
        close(m_listen_fd);
        m_listen_fd = -1;
    }
    m_broadcasting.store(false);
    if (m_broadcast_thread.joinable()) m_broadcast_thread.join();
    m_initialized = false;
}

bool LanTransport::host(std::uint16_t port)
{
    if (!m_initialized) return false;

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0)
    {
        logSocketError("host socket", errno);
        return false;
    }

    int on = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in sa{};
    sa.sin_family      = AF_INET;
    sa.sin_port        = __builtin_bswap16(port);
    sa.sin_addr.s_addr = 0; // INADDR_ANY
    if (bind(srv, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) < 0)
    {
        logSocketError("host bind", errno);
        close(srv);
        return false;
    }
    if (listen(srv, 4) < 0)
    {
        logSocketError("listen", errno);
        close(srv);
        return false;
    }

    m_listen_fd = srv;
    m_port      = port;

    // 255.255.255.255 alone isn't enough: some networks and network stacks drop it. The subnet's own broadcast
    // address is used too, and every address of the local /24 gets a direct beacon in case broadcast is blocked.
    u32 localIp{}, mask{}, gateway{}, dnsA{}, dnsB{};
    const Result ipResult     = nifmGetCurrentIpConfigInfo(&localIp, &mask, &gateway, &dnsA, &dnsB);
    const bool hasSubnet      = R_SUCCEEDED(ipResult) && localIp != 0 && mask != 0;
    const u32 subnetBroadcast = hasSubnet ? (localIp | ~mask) : 0; // Network byte order, like sin_addr.
    if (hasSubnet)
    {
        char ipText[32] = {0}, maskText[32] = {0}, broadcastText[32] = {0};
        inet_ntop(AF_INET, &localIp, ipText, sizeof(ipText));
        inet_ntop(AF_INET, &mask, maskText, sizeof(maskText));
        inet_ntop(AF_INET, &subnetBroadcast, broadcastText, sizeof(broadcastText));
        logger::log("[peer] listening on %s:%u, mask %s, broadcast %s", ipText, port, maskText, broadcastText);
    }
    else { logger::log("[peer] listening on port %u, but there is no network configuration (%X)", port, ipResult); }

    // Broadcast a discovery beacon so peers can find us.
    m_broadcasting.store(true);
    std::string name       = m_name;
    std::uint16_t tcp_port = port;
    m_broadcast_thread     = std::thread(
        [this, name, tcp_port, hasSubnet, localIp, subnetBroadcast]()
        {
            int bsock = socket(AF_INET, SOCK_DGRAM, 0);
            if (bsock < 0)
            {
                logSocketError("beacon socket", errno);
                return;
            }
            int onb = 1;
            setsockopt(bsock, SOL_SOCKET, SO_BROADCAST, &onb, sizeof(onb));
            // Bind to INADDR_ANY so the socket is properly attached.
            struct sockaddr_in baddr{};
            baddr.sin_family      = AF_INET;
            baddr.sin_port        = 0;
            baddr.sin_addr.s_addr = 0;
            bind(bsock, reinterpret_cast<struct sockaddr *>(&baddr), sizeof(baddr));

            struct sockaddr_in dst{};
            dst.sin_family      = AF_INET;
            dst.sin_port        = __builtin_bswap16(PEER_DISCOVERY_PORT);

            Beacon beacon{};
            std::memcpy(beacon.magic, kMagic, 4);
            beacon.tcp_port = tcp_port;
            std::strncpy(beacon.name, name.c_str(), sizeof(beacon.name) - 1);

            const auto sendBeacon = [&](u32 address)
            {
                dst.sin_addr.s_addr = address;
                return sendto(bsock, &beacon, sizeof(beacon), 0, reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst)) >= 0;
            };

            // Sent twice per second, so only the first failure of each kind is logged.
            bool limitedFailed = false;
            bool subnetFailed  = false;

            const u32 localHost = ntohl(localIp);
            u32 sweepHost       = 1;
            while (m_broadcasting.load())
            {
                if (!sendBeacon(htonl(INADDR_BROADCAST)) && !limitedFailed)
                {
                    logSocketError("beacon to 255.255.255.255", errno);
                    limitedFailed = true;
                }
                if (hasSubnet && !sendBeacon(subnetBroadcast) && !subnetFailed)
                {
                    logSocketError("beacon to the subnet broadcast", errno);
                    subnetFailed = true;
                }

                // Most addresses are unused, so failures here are expected and not logged.
                for (int i = 0; hasSubnet && i < PEER_BEACON_SWEEP_COUNT; i++)
                {
                    const u32 target = (localHost & 0xFFFFFF00) | sweepHost;
                    if (target != localHost) { sendBeacon(htonl(target)); }
                    sweepHost = sweepHost >= 254 ? 1 : sweepHost + 1;
                }

                std::this_thread::sleep_for(std::chrono::milliseconds(PEER_BEACON_INTERVAL_MS));
            }
            close(bsock);
        });

    return true;
}

bool LanTransport::discover(std::vector<PeerInfo> &out, std::uint32_t timeout_ms) { return discover(out, timeout_ms, nullptr); }

bool LanTransport::discover(std::vector<PeerInfo> &out, std::uint32_t timeout_ms, const std::atomic<bool> *cancel)
{
    out.clear();
    if (!m_initialized) return false;

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
    {
        logSocketError("discovery socket", errno);
        return false;
    }

    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    struct sockaddr_in bind_addr{};
    bind_addr.sin_family      = AF_INET;
    bind_addr.sin_port        = __builtin_bswap16(PEER_DISCOVERY_PORT);
    bind_addr.sin_addr.s_addr = 0;
    if (bind(s, reinterpret_cast<struct sockaddr *>(&bind_addr), sizeof(bind_addr)) < 0)
    {
        logSocketError("discovery bind", errno);
        close(s);
        return false;
    }

    // Receive timeout.
    struct timeval tv{};
    tv.tv_sec  = 0;
    tv.tv_usec = 500000; // 500 ms per recvfrom
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (cancel && cancel->load()) break;

        Beacon beacon{};
        struct sockaddr_in from{};
        socklen_t flen = sizeof(from);
        ssize_t n      = recvfrom(s, &beacon, sizeof(beacon), 0, reinterpret_cast<struct sockaddr *>(&from), &flen);
        if (n < 0) continue;
        if (n < (ssize_t)sizeof(beacon)) continue;
        if (std::memcmp(beacon.magic, kMagic, 4) != 0) continue;

        PeerInfo info;
        size_t nameLen = 0;
        while (nameLen < sizeof(beacon.name) && beacon.name[nameLen] != '\0') { ++nameLen; }
        info.name.assign(beacon.name, nameLen);
        char ipbuf[32];
        inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
        info.address = ipbuf;
        info.port    = beacon.tcp_port;
        out.push_back(info);

        // Only the first host is ever used, so there's no reason to keep the user waiting.
        break;
    }

    close(s);
    return true;
}

bool LanTransport::connect(const PeerInfo &peer) { return connect(peer, nullptr); }

bool LanTransport::connect(const PeerInfo &peer, const std::atomic<bool> *cancel)
{
    m_peerUnreachable = false;
    if (!m_initialized) return false;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        logSocketError("connect socket", errno);
        return false;
    }

    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port   = __builtin_bswap16(peer.port);
    if (inet_pton(AF_INET, peer.address.c_str(), &sa.sin_addr) != 1)
    {
        logger::log("[peer] connect failed: \"%s\" is not an IPv4 address", peer.address.c_str());
        close(fd);
        return false;
    }

    // Non-blocking connect with a bounded, cancellable wait so a wrong address
    // can never trap the caller (the UI thread joins this worker on cancel/exit).
    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    bool connected = false;
    const int rc   = ::connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
    if (rc == 0) { connected = true; }
    else if (errno != EINPROGRESS)
    {
        m_peerUnreachable = isUnreachable(errno);
        logSocketError("connect", errno);
        close(fd);
        return false;
    }
    else
    {
        constexpr int CONNECT_TIMEOUT_MS = 10000;
        const auto deadline              = std::chrono::steady_clock::now() + std::chrono::milliseconds(CONNECT_TIMEOUT_MS);

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (cancel && cancel->load())
            {
                close(fd);
                return false;
            }

            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);

            struct timeval tv{};
            tv.tv_sec  = 0;
            tv.tv_usec = 100000; // 100 ms so cancel is polled frequently.

            const int ready = select(fd + 1, nullptr, &wfds, nullptr, &tv);
            if (ready < 0)
            {
                if (errno == EINTR) { continue; }
                break;
            }
            if (ready == 0) { continue; }

            int err       = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0)
            {
                if (err == 0) { err = errno; }
                m_peerUnreachable = isUnreachable(err);
                logSocketError("connect", err);
                close(fd);
                return false;
            }

            connected = true;
            break;
        }

        if (!connected)
        {
            m_peerUnreachable = true;
            logger::log("[peer] connect failed: no answer after %d ms", CONNECT_TIMEOUT_MS);
            close(fd);
            return false;
        }
    }

    // Restore blocking mode for the transfer.
    fcntl(fd, F_SETFL, flags);

    m_conn_fd = fd;
    // Set a receive timeout so recv() doesn't block forever.
    struct timeval tv{};
    tv.tv_sec = 10;
    setsockopt(m_conn_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return true;
}

bool LanTransport::send(const void *data, std::size_t len)
{
    if (m_conn_fd < 0) return false;
    return sendAllFd(m_conn_fd, data, len);
}

int LanTransport::recv(void *data, std::size_t len)
{
    if (m_conn_fd < 0) return -1;

    ssize_t n = -1;
    do { n = ::recv(m_conn_fd, data, len, 0); } while (n < 0 && errno == EINTR);

    // The callers only see that the read failed, so the reason has to be logged here.
    if (n == 0) { logger::log("[peer] recv: connection closed by the other console"); }
    else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { logger::log("[peer] recv: timed out"); }
    else if (n < 0) { logSocketError("recv", errno); }

    return static_cast<int>(n);
}

void LanTransport::disconnect()
{
    if (m_conn_fd >= 0)
    {
        close(m_conn_fd);
        m_conn_fd = -1;
    }
    m_broadcasting.store(false);
    if (m_broadcast_thread.joinable()) m_broadcast_thread.join();
    // The listening socket stays open until shutdown() so a host can accept
    // another peer after a completed transfer.
}

bool LanTransport::accept_one(int timeout_ms)
{
    if (m_listen_fd < 0) return false;
    if (timeout_ms < 0) timeout_ms = 0;

    // Wait for the requested interval, then accept without blocking.
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(m_listen_fd, &rfds);
    struct timeval tv{};
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int ready  = select(m_listen_fd + 1, &rfds, nullptr, nullptr, &tv);
    if (ready < 0)
    {
        logSocketError("accept select", errno);
        return false;
    }
    if (ready == 0) return false;

    struct sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    int cl         = accept(m_listen_fd, reinterpret_cast<struct sockaddr *>(&peer), &plen);
    if (cl < 0)
    {
        logSocketError("accept", errno);
        return false;
    }
    m_conn_fd = cl;
    m_broadcasting.store(false); // Found. No need to keep flooding the network during the transfer.

    char ipbuf[32] = {0};
    inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof(ipbuf));
    logger::log("[peer] accepted connection from %s", ipbuf);

    struct timeval rtv{};
    rtv.tv_sec = 10;
    setsockopt(m_conn_fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    return true;
}

int LanTransport::wait_readable(int timeout_ms)
{
    if (m_conn_fd < 0) return -1;

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(m_conn_fd, &rfds);
    struct timeval tv{};
    tv.tv_sec       = timeout_ms / 1000;
    tv.tv_usec      = (timeout_ms % 1000) * 1000;
    const int ready = select(m_conn_fd + 1, &rfds, nullptr, nullptr, &tv);
    if (ready < 0)
    {
        if (errno == EINTR) return 0;
        logSocketError("pairing select", errno);
        return -1;
    }
    return ready > 0 ? 1 : 0;
}

bool LanTransport::is_connected() const { return m_conn_fd >= 0; }
} // namespace peer