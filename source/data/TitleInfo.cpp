#include "data/TitleInfo.hpp"

#include "config/config.hpp"
#include "error.hpp"
#include "graphics/colors.hpp"
#include "graphics/gfxutil.hpp"
#include "logging/logger.hpp"
#include "stringutil.hpp"

#include <algorithm>
#include <cstring>
#include <vector>
#include <zlib.h>

/// @brief Decompresses the NACP title block in place if the title uses the [21.0.0+] compressed format. Defined at bottom.
static void decompress_nacp_titles(NacpStruct &nacp, uint64_t applicationID) noexcept;

//                      ---- Construction ----

data::TitleInfo::TitleInfo(uint64_t applicationID) noexcept
    : m_applicationID(applicationID)
{
    static constexpr size_t SIZE_CTRL_DATA = sizeof(NsApplicationControlData);

    uint64_t controlSize{};

    // This will filter from even trying to fetch control data for system titles.
    const bool isSystem   = applicationID & 0x8000000000000000;
    const bool getError   = !isSystem && error::libnx(nsGetApplicationControlData(NsApplicationControlSource_Storage,
                                                                                m_applicationID,
                                                                                &m_data,
                                                                                SIZE_CTRL_DATA,
                                                                                &controlSize));
    if (!isSystem && !getError) { decompress_nacp_titles(m_data.nacp, m_applicationID); }
    const bool entryError = !getError && error::libnx(nacpGetLanguageEntry(&m_data.nacp, &m_entry));
    if (isSystem || getError)
    {
        const std::string appIDHex = stringutil::get_formatted_string("%04X", m_applicationID & 0xFFFF);
        m_entry                    = &m_data.nacp.lang[SetLanguage_ENUS]; // I'm hoping this is enough?

        std::snprintf(m_entry->name, TitleInfo::SIZE_PATH_SAFE, "%016lX", m_applicationID);
        TitleInfo::get_create_path_safe_title();
    }
    else if (!getError && !entryError)
    {
        m_hasData = true;
        TitleInfo::get_create_path_safe_title();
    }
}

// To do: Make this safer...
data::TitleInfo::TitleInfo(uint64_t applicationID, NsApplicationControlData &controlData) noexcept
    : m_applicationID(applicationID)
    , m_data(controlData)
    , m_hasData(true)
{
    // Cached or SVI control data may still hold the compressed title block.
    decompress_nacp_titles(m_data.nacp, m_applicationID);
    const bool entryError = error::libnx(nacpGetLanguageEntry(&m_data.nacp, &m_entry));
    if (entryError)
    {
        m_entry = &m_data.nacp.lang[SetLanguage_ENUS];
        std::snprintf(m_entry->name, TitleInfo::SIZE_PATH_SAFE, "%016lX", m_applicationID);
    }

    TitleInfo::get_create_path_safe_title();
}

//                      ---- Public functions ----

uint64_t data::TitleInfo::get_application_id() const noexcept { return m_applicationID; }

const NsApplicationControlData *data::TitleInfo::get_control_data() const noexcept { return &m_data; }

bool data::TitleInfo::has_control_data() const noexcept { return m_hasData; }

const char *data::TitleInfo::get_title() const noexcept { return m_entry->name; }

const char *data::TitleInfo::get_path_safe_title() const noexcept { return m_pathSafeTitle; }

const char *data::TitleInfo::get_publisher() const noexcept { return m_entry->author; }

uint64_t data::TitleInfo::get_save_data_owner_id() const noexcept { return m_data.nacp.save_data_owner_id; }

int64_t data::TitleInfo::get_save_data_size(uint8_t saveType) const noexcept
{
    const NacpStruct &nacp = m_data.nacp;
    switch (saveType)
    {
        case FsSaveDataType_Account:   return nacp.user_account_save_data_size;
        case FsSaveDataType_Bcat:      return nacp.bcat_delivery_cache_storage_size;
        case FsSaveDataType_Device:    return nacp.device_save_data_size;
        case FsSaveDataType_Temporary: return nacp.temporary_storage_size;
        case FsSaveDataType_Cache:     return nacp.cache_storage_size;
    }

    return 0;
}

int64_t data::TitleInfo::get_save_data_size_max(uint8_t saveType) const noexcept
{
    const NacpStruct &nacp = m_data.nacp;
    switch (saveType)
    {
        case FsSaveDataType_Account:   return std::max(nacp.user_account_save_data_size, nacp.user_account_save_data_size_max);
        case FsSaveDataType_Bcat:      return nacp.bcat_delivery_cache_storage_size;
        case FsSaveDataType_Device:    return std::max(nacp.device_save_data_size, nacp.device_save_data_size_max);
        case FsSaveDataType_Temporary: return nacp.temporary_storage_size;
        case FsSaveDataType_Cache:     return std::max(nacp.cache_storage_size, nacp.cache_storage_data_and_journal_size_max);
    }

    return 0;
}

int64_t data::TitleInfo::get_journal_size(uint8_t saveType) const noexcept
{
    const NacpStruct &nacp = m_data.nacp;
    switch (saveType)
    {
        case FsSaveDataType_Account:   return nacp.user_account_save_data_journal_size;
        case FsSaveDataType_Bcat:      return nacp.bcat_delivery_cache_storage_size;
        case FsSaveDataType_Device:    return nacp.device_save_data_journal_size;
        case FsSaveDataType_Temporary: return nacp.temporary_storage_size;
        case FsSaveDataType_Cache:     return nacp.cache_storage_journal_size;
    }

    return 0;
}

int64_t data::TitleInfo::get_journal_size_max(uint8_t saveType) const noexcept
{
    const NacpStruct &nacp = m_data.nacp;
    switch (saveType)
    {
        case FsSaveDataType_Account:
            return std::max(nacp.user_account_save_data_journal_size, nacp.user_account_save_data_journal_size_max);
        case FsSaveDataType_Bcat:      return nacp.bcat_delivery_cache_storage_size;
        case FsSaveDataType_Device:    return std::max(nacp.device_save_data_journal_size, nacp.device_save_data_journal_size_max);
        case FsSaveDataType_Temporary: return nacp.temporary_storage_size;
        case FsSaveDataType_Cache:
            return std::max(nacp.cache_storage_journal_size, nacp.cache_storage_data_and_journal_size_max);
    }

    return 0;
}

bool data::TitleInfo::has_save_data_type(uint8_t saveType) const noexcept
{
    const NacpStruct &nacp = m_data.nacp;
    switch (saveType)
    {
        case FsSaveDataType_Account: return nacp.user_account_save_data_size > 0 || nacp.user_account_save_data_size_max > 0;
        case FsSaveDataType_Bcat:    return nacp.bcat_delivery_cache_storage_size > 0;
        case FsSaveDataType_Device:  return nacp.device_save_data_size > 0 || nacp.device_save_data_size_max > 0;
        case FsSaveDataType_Cache:   return nacp.cache_storage_size > 0 || nacp.cache_storage_data_and_journal_size_max > 0;
    }

    return false;
}

sdl::SharedTexture data::TitleInfo::get_icon() const noexcept { return m_icon; }

void data::TitleInfo::set_path_safe_title(const char *newPathSafe) noexcept
{
    const size_t length = std::char_traits<char>::length(newPathSafe);
    if (length >= TitleInfo::SIZE_PATH_SAFE) { return; }

    std::memset(m_pathSafeTitle, 0x00, TitleInfo::SIZE_PATH_SAFE);
    std::memcpy(m_pathSafeTitle, newPathSafe, length);
}

void data::TitleInfo::load_icon()
{
    // This is taken from the NacpStruct.
    static constexpr size_t SIZE_ICON = 0x20000;

    if (m_hasData)
    {
        const std::string textureName = stringutil::get_formatted_string("%016llX", m_applicationID);
        m_icon                        = sdl::TextureManager::load(textureName, m_data.icon, SIZE_ICON);
    }
    else
    {
        const std::string text = stringutil::get_formatted_string("%04X", m_applicationID & 0xFFFF);
        m_icon                 = gfxutil::create_generic_icon(text, 48, colors::DIALOG_DARK, colors::WHITE);
    }
}

//                      ---- Private functions ----

void data::TitleInfo::get_create_path_safe_title() noexcept
{
    // Check if the title has a custom output path instead.
    const bool hasCustom = config::has_custom_path(m_applicationID);
    if (hasCustom)
    {
        // Read it into our local buffer.
        config::get_custom_path(m_applicationID, m_pathSafeTitle, TitleInfo::SIZE_PATH_SAFE);
        return;
    }

    // This is whether or not to use the title ID. It's used to bypass the English check.
    const bool useTitleId = config::get_by_key(config::keys::USE_TITLE_IDS);
    const bool useEnglish = config::get_by_key(config::keys::ENGLISH_SAFE_TITLES);

    // Grab the English title in case it's needed.
    const char *englishTitle{};
    const bool hasEnglish = TitleInfo::get_english_title(&englishTitle);

    // Final condition for override.
    const bool englishSafeTitle = useEnglish && hasEnglish;

    // This is our final string to use.
    const char *safeTarget = englishSafeTitle ? englishTitle : m_entry->name;

    const bool sanitized = !useTitleId && stringutil::sanitize_string_for_path(safeTarget, m_pathSafeTitle, SIZE_PATH_SAFE);
    if (useTitleId || !sanitized) { std::snprintf(m_pathSafeTitle, TitleInfo::SIZE_PATH_SAFE, "%016lX", m_applicationID); }
}

bool data::TitleInfo::get_english_title(const char **titleOut) const noexcept
{
    // These are the indexes for the english titles.
    static constexpr uint8_t ENUS_INDEX = 0;
    static constexpr uint8_t ENGB_INDEX = 1;

    // Grab the pointers to them.
    const char *enUs = m_data.nacp.lang[ENUS_INDEX].name;
    const char *enGb = m_data.nacp.lang[ENGB_INDEX].name;

    // If they're both empty, return false.
    if (enUs[0] == 0x00 && enGb[0] == 0x00) { return false; }

    // Get the length. Assign whichever is longer.
    const size_t enUsLength = std::char_traits<char>::length(enUs);
    const size_t enGbLength = std::char_traits<char>::length(enGb);

    // Assign whichever is longer. EnUS wins on match.
    *titleOut = enUsLength >= enGbLength ? enUs : enGb;

    return true;
}

static void decompress_nacp_titles(NacpStruct &nacp, uint64_t applicationID) noexcept
{
    // TitlesDataFormat [21.0.0+]: 0 = plain array of 16 entries, 1 = Deflate. libnx doesn't name this byte yet.
    static constexpr size_t OFFSET_TITLES_DATA_FORMAT = 0x3215;
    static constexpr uint8_t FORMAT_DEFLATE           = 1;
    // Compressed layout inside lang[]: u16 little-endian DataSize, then raw Deflate data (no zlib header).
    static constexpr size_t SIZE_HEADER     = 2;
    static constexpr size_t SIZE_TITLES     = sizeof(nacp.lang);          // 0x3000, 16 entries.
    static constexpr size_t SIZE_DECOMPRESS = sizeof(NacpLanguageEntry) * 32; // Room for newer languages (Polish, Thai...).

    uint8_t *raw = reinterpret_cast<uint8_t *>(&nacp);
    if (raw[OFFSET_TITLES_DATA_FORMAT] != FORMAT_DEFLATE) { return; }

    const uint8_t *titles   = reinterpret_cast<const uint8_t *>(nacp.lang);
    const size_t dataSize   = titles[0] | (titles[1] << 8);
    if (dataSize == 0 || dataSize > SIZE_TITLES - SIZE_HEADER)
    {
        logger::log("NACP %016lX: invalid compressed title size 0x%zX", applicationID, dataSize);
        return;
    }

    std::vector<uint8_t> output(SIZE_DECOMPRESS, 0);
    z_stream stream{};
    stream.next_in   = const_cast<Bytef *>(titles + SIZE_HEADER);
    stream.avail_in  = static_cast<uInt>(dataSize);
    stream.next_out  = output.data();
    stream.avail_out = static_cast<uInt>(output.size());

    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
    {
        logger::log("NACP %016lX: inflateInit2 failed", applicationID);
        return;
    }
    const int result        = inflate(&stream, Z_FINISH);
    const size_t outputSize = stream.total_out;
    inflateEnd(&stream);

    // Z_BUF_ERROR only means there was more than our buffer holds; the first 16 entries are still complete.
    if ((result != Z_STREAM_END && result != Z_BUF_ERROR) || outputSize == 0)
    {
        logger::log("NACP %016lX: title inflate failed (%d)", applicationID, result);
        return;
    }

    // Entries keep the same order, so the first 16 map straight onto lang[]. Extra entries (16+) are dropped.
    std::memset(nacp.lang, 0x00, SIZE_TITLES);
    std::memcpy(nacp.lang, output.data(), std::min(outputSize, SIZE_TITLES));
    raw[OFFSET_TITLES_DATA_FORMAT] = 0; // Now a plain array, so the cache stores it decompressed.
}
