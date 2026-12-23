#include "tasks/saveimport.hpp"

#include "appstates/MainMenuState.hpp"
#include "appstates/SaveImportState.hpp"
#include "config/config.hpp"
#include "data/data.hpp"
#include "error.hpp"
#include "fs/fs.hpp"
#include "fslib.hpp"
#include "logging/logger.hpp"
#include "strings/strings.hpp"
#include "stringutil.hpp"
#include "ui/PopMessageManager.hpp"

#include <string>
#include <string_view>

// Imports one backup and returns false instead of terminating the batch, so a
// single bad file does not stop the remaining entries. copyTask receives
// byte-level copy progress; it can be null when the caller only tracks files.
// logTag starts every log line so an import can be matched to its transfer.
static bool import_one(sys::ProgressTask *task,
                       sys::ProgressTask *copyTask,
                       data::User *user,
                       const fslib::Path &target,
                       const std::string &logTag,
                       bool notifyFailure);
static bool test_for_save(data::User *user, const fs::SaveMetaData &saveMeta);

// Backs up the save an import is about to replace. Returns false only if there
// was something to back up and it could not be done.
static bool backup_current_save(sys::ProgressTask *copyTask,
                                data::User *user,
                                const FsSaveDataInfo *saveInfo,
                                uint64_t applicationID,
                                const char *tag);
static bool create_save_data_from_meta(sys::ProgressTask *task, data::User *user, const fs::SaveMetaData &saveMeta);

void tasks::saveimport::import_save_backup(sys::threadpool::JobData taskData)
{
    auto castData = std::static_pointer_cast<SaveImportState::DataStruct>(taskData);

    sys::ProgressTask *task = static_cast<sys::ProgressTask *>(castData->task);
    if (error::is_null(task)) { return; }

    import_one(task, task, castData->user, castData->path, "[import]", true);
    task->complete();
}

// Applies every path to one user. The UI polls BatchData::started and
// BatchData::finished, then reads succeeded and failed for the summary.
void tasks::saveimport::import_save_backups(sys::threadpool::JobData taskData)
{
    auto castData = std::static_pointer_cast<tasks::saveimport::BatchData>(taskData);

    sys::ProgressTask *task = static_cast<sys::ProgressTask *>(castData->task);
    data::User *user        = castData->user;
    if (error::is_null(task))
    {
        castData->finished = true;
        return;
    }

    castData->started = true;

    const int total = static_cast<int>(castData->paths.size());
    task->reset(total);

    const char *statusFormat = strings::get_by_name(strings::names::PEER, 53);

    for (int i = 0; i < total; i++)
    {
        const fslib::Path &path = castData->paths[i];
        const char *filename    = path.get_filename();

        std::string status = stringutil::get_formatted_string(statusFormat ? statusFormat : "Applying %d/%d: %s",
                                                              i + 1,
                                                              total,
                                                              filename);
        task->set_status(status);

        if (import_one(task, nullptr, user, path, castData->logTag, false)) { castData->succeeded++; }
        else { castData->failed++; }

        task->update_current(i + 1);
    }

    castData->finished = true;
    task->complete();
}

static bool import_one(sys::ProgressTask *task,
                       sys::ProgressTask *copyTask,
                       data::User *user,
                       const fslib::Path &target,
                       const std::string &logTag,
                       bool notifyFailure)
{
    if (error::is_null({task, user})) { return false; }

    const char *tag              = logTag.c_str();
    const std::string targetPath = target.string();

    // Logs the reason and shows an existing message if the caller has no summary of its own.
    const auto fail = [&](const char *reason, std::string_view stringName, int stringIndex)
    {
        logger::log("%s import FAILED: %s (%s)", tag, reason, targetPath.c_str());
        if (notifyFailure)
        {
            const char *popFailed = strings::get_by_name(stringName, stringIndex);
            ui::PopMessageManager::push_message(ui::PopMessageManager::DEFAULT_TICKS, popFailed);
        }
        return false;
    };

    fs::SaveMetaData metaData{};
    const bool metaRead = fs::read_save_meta(target, metaData);
    if (!metaRead || metaData.revision < 1) { return fail("invalid save meta", strings::names::BACKUPMENU_POPS, 11); }

    logger::log("%s import start: %s, user \"%s\", title %016llX, backup save size %lld, journal %lld",
                tag,
                targetPath.c_str(),
                user->get_nickname(),
                static_cast<unsigned long long>(metaData.applicationID),
                static_cast<long long>(metaData.saveDataSize),
                static_cast<long long>(metaData.journalSize));

    // Everything that can be checked is checked before the current save is touched.
    const bool isDir = fslib::directory_exists(target);
    fs::MiniUnzip unzip{};
    if (isDir)
    {
        if (!fs::directory_has_contents(target)) { return fail("backup is empty", strings::names::BACKUPMENU_POPS, 1); }
    }
    else
    {
        if (!fs::zip_has_contents(target)) { return fail("backup is empty", strings::names::BACKUPMENU_POPS, 1); }

        const bool intact = unzip.open(target) && fs::zip_is_intact(unzip);
        if (!intact) { return fail("ZIP is damaged", strings::names::BACKUPMENU_POPS, 3); }
    }

    const bool saveExists  = test_for_save(user, metaData);
    const bool saveCreated = !saveExists && create_save_data_from_meta(task, user, metaData);
    if (!saveExists && !saveCreated) { return fail("could not create the save", strings::names::SAVECREATE_POPS, 1); }

    const FsSaveDataInfo *saveInfo = user->get_save_info_by_id(metaData.applicationID);
    if (error::is_null(saveInfo)) { return fail("save info not found", strings::names::BACKUPMENU_POPS, 14); }

    // Nothing below this point can be undone without this backup.
    if (saveExists && !backup_current_save(copyTask, user, saveInfo, metaData.applicationID, tag))
    {
        return fail("could not back up the current save, it was left untouched", strings::names::BACKUPMENU_POPS, 5);
    }

    // An existing save can be smaller than the one in the backup. It needs to be extended while it isn't mounted.
    if (!fs::process_save_meta_data(saveInfo, metaData))
    {
        return fail("could not extend the save", strings::names::BACKUPMENU_POPS, 11);
    }

    // The journal of the save being written is what limits a commit, not the one from the other console.
    FsSaveDataExtraData extraData{};
    if (!fs::read_save_extra_data(saveInfo, extraData))
    {
        return fail("could not read the save's sizes", strings::names::BACKUPMENU_POPS, 11);
    }

    logger::log("%s import target: %s save, size %lld, journal %lld",
                tag,
                saveExists ? "existing" : "new",
                static_cast<long long>(extraData.data_size),
                static_cast<long long>(extraData.journal_size));

    fs::ScopedSaveMount saveMount{fs::DEFAULT_SAVE_MOUNT, saveInfo};
    if (!saveMount.is_open()) { return fail("could not mount the save", strings::names::BACKUPMENU_POPS, 14); }

    // Files left over from the previous save would mix with the imported ones.
    const bool wipeError = error::fslib(fslib::delete_directory_recursively(fs::DEFAULT_SAVE_ROOT)) ||
                           error::fslib(fslib::commit_data_to_file_system(fs::DEFAULT_SAVE_MOUNT));
    if (wipeError) { return fail("could not clear the current save", strings::names::BACKUPMENU_POPS, 2); }

    const int64_t journalSize = extraData.journal_size;
    const bool written        = isDir ? fs::copy_directory_commit(target, fs::DEFAULT_SAVE_ROOT, journalSize, copyTask)
                                      : fs::copy_zip_to_directory(unzip, fs::DEFAULT_SAVE_ROOT, journalSize, copyTask);
    if (!written) { return fail("not every file was written, the save is incomplete", strings::names::IO_POPS, 0); }

    logger::log("%s import OK: %s", tag, targetPath.c_str());
    return true;
}

static bool backup_current_save(sys::ProgressTask *copyTask,
                                data::User *user,
                                const FsSaveDataInfo *saveInfo,
                                uint64_t applicationID,
                                const char *tag)
{
    // This is the same setting the normal restore uses.
    if (!config::get_by_key(config::keys::AUTO_BACKUP_ON_RESTORE))
    {
        logger::log("%s auto backup is disabled in the settings", tag);
        return true;
    }

    fs::ScopedSaveMount saveMount{fs::DEFAULT_SAVE_MOUNT, saveInfo};
    if (!saveMount.is_open()) { return false; }

    if (!fs::directory_has_contents(fs::DEFAULT_SAVE_ROOT))
    {
        logger::log("%s the current save is empty, no auto backup needed", tag);
        return true;
    }

    data::TitleInfo *titleInfo = data::get_title_info_by_id(applicationID);
    if (error::is_null(titleInfo)) { return false; }

    const fslib::Path titleDir{config::get_working_directory() / titleInfo->get_path_safe_title()};
    const bool dirExists = fslib::directory_exists(titleDir);
    if (!dirExists && error::fslib(fslib::create_directories_recursively(titleDir))) { return false; }

    const std::string dateString = stringutil::get_date_string();
    const std::string backupName =
        stringutil::get_formatted_string("AUTO - %s - %s.zip", user->get_path_safe_nickname(), dateString.c_str());
    const fslib::Path backupPath{titleDir / backupName};
    const std::string backupString = backupPath.string();

    fs::SaveMetaData saveMeta{};
    fs::MiniZip zip{backupPath};
    bool created = zip.is_open() && fs::fill_save_meta_data(saveInfo, saveMeta) && zip.open_new_file(fs::NAME_SAVE_META) &&
                   zip.write(&saveMeta, fs::SIZE_SAVE_META) && zip.close_current_file() &&
                   fs::copy_directory_to_zip(fs::DEFAULT_SAVE_ROOT, zip, copyTask);
    zip.close();

    // Read it back from the SD card. This is the only copy of the save once the import starts.
    if (created)
    {
        fs::MiniUnzip unzip{backupPath};
        created = unzip.is_open() && fs::zip_is_intact(unzip);
    }

    if (!created)
    {
        logger::log("%s auto backup FAILED: %s", tag, backupString.c_str());
        if (fslib::file_exists(backupPath)) { error::fslib(fslib::delete_file(backupPath)); }
        return false;
    }

    logger::log("%s auto backup OK: %s", tag, backupString.c_str());
    return true;
}

static bool test_for_save(data::User *user, const fs::SaveMetaData &saveMeta)
{
    const FsSaveDataType saveType = user->get_account_save_type();

    bool mounted{};
    switch (saveType)
    {
        case FsSaveDataType_Account:
        {
            mounted =
                fslib::open_account_save_file_system(fs::DEFAULT_SAVE_MOUNT, saveMeta.applicationID, user->get_account_id());
        }
        break;

        case FsSaveDataType_Bcat:
        {
            mounted = fslib::open_bcat_save_file_system(fs::DEFAULT_SAVE_MOUNT, saveMeta.applicationID);
        }
        break;

        case FsSaveDataType_Device:
        {
            mounted = fslib::open_device_save_file_system(fs::DEFAULT_SAVE_MOUNT, saveMeta.applicationID);
        }
        break;

        case FsSaveDataType_Cache:
        {
            mounted = fslib::open_cache_save_file_system(fs::DEFAULT_SAVE_MOUNT,
                                                         saveMeta.applicationID,
                                                         saveMeta.saveDataIndex,
                                                         static_cast<FsSaveDataSpaceId>(saveMeta.saveDataIndex));
        }
        break;

        default: return false;
    }

    if (mounted) { fslib::close_file_system(fs::DEFAULT_SAVE_MOUNT); }

    return mounted;
}

static bool create_save_data_from_meta(sys::ProgressTask *task, data::User *user, const fs::SaveMetaData &saveMeta)
{
    if (error::is_null({task, user})) { return false; }

    // Gonna borrow this.
    const char *statusFormat = strings::get_by_name(strings::names::USEROPTION_STATUS, 0);
    const std::string hexID  = stringutil::get_formatted_string("%016llX", saveMeta.applicationID);
    std::string status       = stringutil::get_formatted_string(statusFormat, hexID.c_str());
    task->set_status(status);

    const bool saveCreated = fs::create_save_data_for(user, saveMeta);
    if (!saveCreated) { return false; }

    // Need to reload and refresh to reflect changes.
    user->clear_data_entries();
    user->load_user_data();
    MainMenuState::refresh_view_states();

    return true;
}
