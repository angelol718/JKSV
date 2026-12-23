#include "peer/TransferLog.hpp"

#include "logging/logger.hpp"

#include <array>
#include <cstdarg>
#include <cstdio>

namespace peer
{
void TransferLog::set_session(const std::uint8_t *nonces, std::size_t len)
{
    // FNV-1a. This only labels log lines, so it doesn't need to be secure.
    std::uint32_t hash = 2166136261u;
    for (std::size_t i = 0; i < len; i++) { hash = (hash ^ nonces[i]) * 16777619u; }

    std::array<char, 32> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "[peer %08X]", static_cast<unsigned>(hash));
    m_tag = buffer.data();
}

void TransferLog::write(const char *format, ...) const
{
    std::array<char, 0x800> buffer{};
    std::va_list args{};
    va_start(args, format);
    std::vsnprintf(buffer.data(), buffer.size(), format, args);
    va_end(args);

    logger::log("%s %s", m_tag.c_str(), buffer.data());
}
} // namespace peer
