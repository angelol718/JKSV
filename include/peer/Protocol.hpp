#pragma once

#include <cstdint>

namespace peer
{
/// @brief TCP port used for the peer session.
inline constexpr std::uint16_t PEER_TCP_PORT = 55555;

/// @brief UDP port used for discovery beacons.
inline constexpr std::uint16_t PEER_DISCOVERY_PORT = 55556;

/// @brief Total time the host waits for a peer before reporting a timeout.
/// @note This has to cover a failed scan plus typing an IP address on the other console.
inline constexpr int PEER_HOST_WAIT_MS = 300000;

/// @brief Poll interval used while waiting for a peer.
inline constexpr int PEER_HOST_POLL_MS = 100;

/// @brief Time a console waits for its own user, and then for the other console, to confirm the pairing code.
inline constexpr int PEER_PAIRING_WAIT_MS = 60000;

/// @brief Poll interval used while waiting for either pairing confirmation.
inline constexpr int PEER_PAIRING_POLL_MS = 100;

/// @brief Interval between discovery beacons.
inline constexpr int PEER_BEACON_INTERVAL_MS = 500;

/// @brief Addresses that get a direct beacon per interval. A /24 network is covered in 8 intervals (4 seconds).
inline constexpr int PEER_BEACON_SWEEP_COUNT = 32;

/// @brief Longest time spent listening for discovery beacons before falling back to a manual address.
/// @note Has to be longer than one full sweep. The scan ends as soon as a host is found.
inline constexpr int PEER_DISCOVERY_WAIT_MS = 8000;
} // namespace peer
