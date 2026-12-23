#include "tasks/update.hpp"

#include "JKSV.hpp"
#include "appstates/ConfirmState.hpp"
#include "appstates/MainMenuState.hpp"
#include "builddate.hpp"
#include "cmdargs.hpp"
#include "curl/curl.hpp"
#include "error.hpp"
#include "json.hpp"
#include "logging/logger.hpp"
#include "strings/strings.hpp"
#include "stringutil.hpp"
#include "ui/PopMessageManager.hpp"

#include <array>
#include <string>
#include <string_view>
#include <switch.h>

namespace
{
    /// @brief JKSV Peer releases live on the fork, not upstream. Upstream JKSV.nro would overwrite JKSV-Peer.nro.
    constexpr const char *URL_GIT_API = "https://api.github.com/repos/angelol718/JKSV/releases/latest";

    /// @brief Name of the release asset to download.
    constexpr const char *NAME_RELEASE_ASSET = "JKSV-Peer.nro";

    /// @brief Everything the download callback needs. The file is hashed while it's written.
    struct UpdateDownload
    {
        fslib::File *file{};
        sys::ProgressTask *task{};
        Sha256Context hash{};
        uint64_t written{};
    };
} // namespace

// Defined at bottom.
static std::string get_git_json(curl::Handle &handle);
static json_object *find_release_asset(json_object *assets);
static bool get_date_as_ints(std::string_view dateString, int &month, int &day, int &year);
static size_t write_update(const char *buffer, size_t size, size_t count, UpdateDownload *download);
static bool download_nro(curl::Handle &handle,
                         const char *url,
                         uint64_t expectedSize,
                         const char *expectedDigest,
                         const fslib::Path &dest,
                         sys::ProgressTask *task);
static bool is_nro(const fslib::Path &path);
static bool replace_nro(const fslib::Path &newNro, const fslib::Path &location);

void tasks::update::check_for_update(sys::threadpool::JobData jobData)
{
    auto castData                = std::static_pointer_cast<MainMenuState::DataStruct>(jobData);
    MainMenuState *spawningState = castData->spawningState;

    // The request itself is the test. The system's connection status can lag behind, or stay offline if Nintendo's servers
    // are blocked.
    curl::Handle curlHandle   = curl::new_handle();
    const std::string gitJson = get_git_json(curlHandle);
    json::Object parser       = json::new_object(json_tokener_parse, gitJson.c_str());
    json_object *tagName      = parser ? json::get_object(parser, "tag_name") : nullptr;
    if (!tagName)
    {
        logger::log("Update check: no release info (HTTP %ld, %zu bytes)",
                    curl::get_response_code(curlHandle),
                    gitJson.length());
        spawningState->signal_update_check_failed();
        return;
    }

    int month{}, day{}, year{};
    const char *dateString = json_object_get_string(tagName);
    if (!get_date_as_ints(dateString, month, day, year))
    {
        logger::log("Update check: \"%s\" is not a DD/MM/YYYY tag", dateString);
        return;
    }

    const bool greaterYear     = year > builddate::YEAR;
    const bool greaterMonth    = year == builddate::YEAR && month > builddate::MONTH;
    const bool greaterDay      = year == builddate::YEAR && month == builddate::MONTH && day > builddate::DAY;
    const bool updateAvailable = greaterYear || greaterMonth || greaterDay;
    logger::log("Update check: installed %02d/%02d/%04d, latest %s, %s",
                builddate::DAY,
                builddate::MONTH,
                builddate::YEAR,
                dateString,
                updateAvailable ? "update available" : "up to date");
    if (updateAvailable) { spawningState->signal_update_found(); }
}

void tasks::update::download_update(sys::threadpool::JobData jobData)
{
    auto castData           = std::static_pointer_cast<sys::Task::DataStruct>(jobData);
    sys::ProgressTask *task = static_cast<sys::ProgressTask *>(castData->task);
    if (error::is_null(task)) { return; }

    curl::Handle downloadCurl = curl::new_handle();
    const std::string gitJson = get_git_json(downloadCurl);
    json::Object parser       = json::new_object(json_tokener_parse, gitJson.c_str());
    if (!parser) { TASK_FINISH_RETURN(task); }

    const char *downloadingFormat = strings::get_by_name(strings::names::IO_STATUSES, 4);
    std::string status            = stringutil::get_formatted_string(downloadingFormat, NAME_RELEASE_ASSET);
    task->set_status(status);

    json_object *assets = json::get_object(parser, "assets");
    if (!assets) { TASK_FINISH_RETURN(task); }

    json_object *asset = find_release_asset(assets);
    if (!asset) { TASK_FINISH_RETURN(task); }

    json_object *downloadUrl  = json_object_object_get(asset, "browser_download_url");
    json_object *downloadSize = json_object_object_get(asset, "size");
    if (!downloadUrl || !downloadSize) { TASK_FINISH_RETURN(task); }

    const char *nroUrl     = json_object_get_string(downloadUrl);
    const uint64_t nroSize = json_object_get_uint64(downloadSize);
    task->reset(static_cast<double>(nroSize));

    const auto fail = [&](const char *reason)
    {
        logger::log("Update failed: %s. The installed version was not changed.", reason);
        const char *popFailed = strings::get_by_name(strings::names::BACKUPMENU_POPS, 9);
        ui::PopMessageManager::push_message(ui::PopMessageManager::DEFAULT_TICKS, popFailed, ui::PopKind::Error);
        task->complete();
    };

    // To do: Figure out how to get the argument from main here.
    const char *location = cmdargs::get(0); // This is the location from the command line args.
    if (error::is_null(location)) { return fail("unknown NRO location"); }

    // The installed NRO is only touched once the new one is complete and verified. The extension keeps hbmenu from listing it.
    const fslib::Path nroPath{location};
    const fslib::Path newPath{nroPath + ".new"};
    const char *digest = json_object_get_string(json_object_object_get(asset, "digest"));

    const bool downloaded = download_nro(downloadCurl, nroUrl, nroSize, digest, newPath, task);
    if (!downloaded || !is_nro(newPath))
    {
        if (fslib::file_exists(newPath)) { error::fslib(fslib::delete_file(newPath)); }
        return fail("the download is incomplete or damaged");
    }

    if (!replace_nro(newPath, nroPath)) { return fail("could not replace the NRO"); }

    logger::log("Update installed: %s", location);
    task->complete();

    JKSV::request_quit();
}

static size_t write_update(const char *buffer, size_t size, size_t count, UpdateDownload *download)
{
    const size_t dataSize = size * count;

    // Returning anything else than dataSize makes curl abort the transfer.
    if (download->file->write(buffer, dataSize) != static_cast<ssize_t>(dataSize)) { return 0; }

    sha256ContextUpdate(&download->hash, buffer, dataSize);
    download->written += dataSize;
    download->task->update_current(static_cast<double>(download->written));

    return dataSize;
}

static bool download_nro(curl::Handle &handle,
                         const char *url,
                         uint64_t expectedSize,
                         const char *expectedDigest,
                         const fslib::Path &dest,
                         sys::ProgressTask *task)
{
    // Abort if less than 1 byte/s arrives for this long, instead of waiting forever on a dead connection.
    static constexpr long STALL_SECONDS = 30;

    fslib::File file{dest, FsOpenMode_Create | FsOpenMode_Write, static_cast<int64_t>(expectedSize)};
    if (error::fslib(file.is_open())) { return false; }

    UpdateDownload download{.file = &file, .task = task};
    sha256ContextCreate(&download.hash);

    curl::prepare_get(handle);
    curl::set_option(handle, CURLOPT_URL, url);
    curl::set_option(handle, CURLOPT_WRITEFUNCTION, write_update);
    curl::set_option(handle, CURLOPT_WRITEDATA, &download);
    curl::set_option(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl::set_option(handle, CURLOPT_FAILONERROR, 1L);
    curl::set_option(handle, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl::set_option(handle, CURLOPT_LOW_SPEED_TIME, STALL_SECONDS);

    const bool performed = curl::perform(handle);
    const bool flushed   = file.flush();
    if (!performed || !flushed || download.written != expectedSize)
    {
        logger::log("Update download: got %llu of %llu bytes",
                    static_cast<unsigned long long>(download.written),
                    static_cast<unsigned long long>(expectedSize));
        return false;
    }

    // GitHub lists the asset's hash as "sha256:<hex>". Older releases might not have one.
    static constexpr std::string_view DIGEST_PREFIX = "sha256:";
    const std::string_view digest{expectedDigest ? expectedDigest : ""};
    if (digest.substr(0, DIGEST_PREFIX.length()) != DIGEST_PREFIX) { return true; }

    std::array<uint8_t, SHA256_HASH_SIZE> hash{};
    sha256ContextGetHash(&download.hash, hash.data());

    std::string hashString{};
    for (const uint8_t byte : hash) { hashString += stringutil::get_formatted_string("%02x", byte); }

    const bool hashMatches = digest.substr(DIGEST_PREFIX.length()) == hashString;
    if (!hashMatches) { logger::log("Update download: SHA-256 mismatch"); }
    return hashMatches;
}

static bool is_nro(const fslib::Path &path)
{
    static constexpr int64_t OFFSET_MAGIC        = 0x10;
    static constexpr std::string_view NRO_MAGIC = "NRO0";

    std::array<char, 4> magic{};
    fslib::File nro{path, FsOpenMode_Read};
    if (error::fslib(nro.is_open())) { return false; }

    nro.seek(OFFSET_MAGIC, nro.BEGINNING);
    const bool magicRead = nro.read(magic.data(), magic.size()) == static_cast<ssize_t>(magic.size());
    return magicRead && std::string_view{magic.data(), magic.size()} == NRO_MAGIC;
}

static bool replace_nro(const fslib::Path &newNro, const fslib::Path &location)
{
    // The old NRO is kept until the new one is in place, so there's always a complete copy on the SD card.
    const fslib::Path oldNro{location + ".old"};
    if (fslib::file_exists(oldNro) && error::fslib(fslib::delete_file(oldNro))) { return false; }

    // RomFS keeps the running NRO open, which would block renaming it.
    error::libnx(romfsExit());

    const bool backedUp = !error::fslib(fslib::rename_file(location, oldNro));
    const bool replaced = backedUp && !error::fslib(fslib::rename_file(newNro, location));
    if (!replaced)
    {
        if (backedUp) { error::fslib(fslib::rename_file(oldNro, location)); }
        error::fslib(fslib::delete_file(newNro));
        error::libnx(romfsInit());
        return false;
    }

    error::fslib(fslib::delete_file(oldNro));
    return true;
}

static std::string get_git_json(curl::Handle &handle)
{
    std::string response{};
    curl::prepare_get(handle);
    curl::set_option(handle, CURLOPT_TIMEOUT, 20L); // Don't hold a pool thread on a dead connection.
    curl::set_option(handle, CURLOPT_URL, URL_GIT_API);
    curl::set_option(handle, CURLOPT_WRITEFUNCTION, curl::write_response_string);
    curl::set_option(handle, CURLOPT_WRITEDATA, &response);
    curl::set_option(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl::perform(handle);

    return response;
}

static json_object *find_release_asset(json_object *assets)
{
    // Match by name instead of taking index 0, so an extra asset can never be written over the NRO.
    const size_t assetCount = json_object_array_length(assets);
    for (size_t i = 0; i < assetCount; i++)
    {
        json_object *asset = json_object_array_get_idx(assets, i);
        json_object *name  = asset ? json_object_object_get(asset, "name") : nullptr;
        if (name && std::string_view{json_object_get_string(name)} == NAME_RELEASE_ASSET) { return asset; }
    }
    return nullptr;
}

// JKSV Peer release tags are DD/MM/YYYY (e.g. 21/12/2026). Upstream uses MM/DD/YYYY.
static bool get_date_as_ints(std::string_view dateString, int &month, int &day, int &year)
{
    size_t daySlash = dateString.find_first_of('/');
    if (daySlash == dateString.npos) { return false; }

    const std::string dayString{dateString.substr(0, daySlash)};

    size_t monthSlash = dateString.find_first_of('/', ++daySlash);
    if (monthSlash == dateString.npos) { return false; }

    const std::string monthString{dateString.substr(daySlash, monthSlash - daySlash)};
    const std::string yearString{dateString.substr(++monthSlash, dateString.npos)};

    day   = std::strtol(dayString.c_str(), nullptr, 10);
    month = std::strtol(monthString.c_str(), nullptr, 10);
    year  = std::strtol(yearString.c_str(), nullptr, 10);

    return day >= 1 && day <= 31 && month >= 1 && month <= 12 && year > 0;
}
