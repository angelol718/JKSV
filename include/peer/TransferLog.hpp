#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace peer
{
/// @brief Writes the steps of one transfer to JKSV.log.
///
/// Every line starts with "[peer XXXXXXXX]". The ID is derived from the pairing
/// nonces, so both consoles log the same one and their logs can be matched even
/// when a clock is wrong. Lines written before pairing use "--------".
class TransferLog
{
public:
    /// @brief Derives the shared ID from the combined pairing nonces.
    /// @param nonces Host nonce followed by the receiver nonce.
    /// @param len Length of @p nonces.
    void set_session(const std::uint8_t *nonces, std::size_t len);

    /// @brief Writes one line.
    /// @param format printf style format.
    void write(const char *format, ...) const __attribute__((format(printf, 2, 3)));

    /// @brief Returns the prefix, for code that logs on behalf of this transfer.
    const std::string &tag() const { return m_tag; }

private:
    std::string m_tag{"[peer --------]"}; ///< Prefix of every line.
};
} // namespace peer
