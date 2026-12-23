#include "fs/zip.hpp"

#include "BufferQueue.hpp"
#include "config/config.hpp"
#include "error.hpp"
#include "fs/SaveMetaData.hpp"
#include "logging/logger.hpp"
#include "strings/strings.hpp"
#include "stringutil.hpp"
#include "sys/sys.hpp"
#include "ui/PopMessageManager.hpp"

#include <cstring>
#include <ctime>

namespace
{
    /// @brief Buffer limit for queues.
    constexpr int SIZE_BUFFER_LIMIT = 128;

    /// @brief Buffer size used for writing files to ZIP.
    constexpr size_t SIZE_ZIP_BUFFER = 0x10000;

    /// @brief Buffer size used for decompressing files from ZIP.
    constexpr size_t SIZE_UNZIP_BUFFER = 0x80000;

    // Shared struct for Zip/File IO
    // clang-format off
    struct ZipReadStruct : sys::threadpool::DataStruct
    {
        fslib::File *source{};
        BufferQueue bufferQueue{SIZE_BUFFER_LIMIT};
    };

    struct UnzipReadStruct : sys::threadpool::DataStruct
    {
        fs::MiniUnzip *unzip{};
        BufferQueue bufferQueue{SIZE_BUFFER_LIMIT};
    };
    // clang-format on
} // namespace

// Function for reading files for Zipping.
static void zip_read_thread_function(sys::threadpool::JobData jobData)
{
    auto castData = std::static_pointer_cast<ZipReadStruct>(jobData);

    auto &bufferQueue      = castData->bufferQueue;
    fslib::File &source    = *castData->source;
    const int64_t fileSize = source.get_size();

    for (int64_t i = 0; i < fileSize;)
    {
        auto chunkBuffer = std::make_unique<sys::Byte[]>(SIZE_ZIP_BUFFER);
        const ssize_t readSize = source.read(chunkBuffer.get(), SIZE_ZIP_BUFFER);
        if (readSize <= 0)
        {
            // A failed or short read would otherwise loop forever. Log it and push an empty buffer so the writer stops.
            logger::log("fs::copy_directory_to_zip: read failed at offset %lld of %lld (%lld, %s)",
                        static_cast<long long>(i),
                        static_cast<long long>(fileSize),
                        static_cast<long long>(readSize),
                        fslib::error::get_string());
            auto endBuffer = std::make_unique<sys::Byte[]>(1);
            while (!bufferQueue.try_push(endBuffer, 0)) { BufferQueue::default_delay(); }
            return;
        }

        while (!bufferQueue.try_push(chunkBuffer, static_cast<size_t>(readSize))) { BufferQueue::default_delay(); }
        i += readSize;
    }
}

// Function for reading data from Zip to buffer.
static void unzip_read_thread_function(sys::threadpool::JobData jobData)
{
    auto castData = std::static_pointer_cast<UnzipReadStruct>(jobData);

    auto &bufferQueue      = castData->bufferQueue;
    fs::MiniUnzip &unzip   = *castData->unzip;
    const int64_t fileSize = unzip.get_uncompressed_size();

    for (int64_t i = 0; i < fileSize;)
    {
        auto chunkBuffer = std::make_unique<sys::Byte[]>(SIZE_UNZIP_BUFFER);
        const ssize_t readSize = unzip.read(chunkBuffer.get(), SIZE_UNZIP_BUFFER);
        if (readSize <= 0)
        {
            // A failed or short read would otherwise loop forever. Log it and push an empty buffer so the writer stops.
            logger::log("fs::copy_zip_to_directory: read failed at offset %lld of %lld (%lld, %s)",
                        static_cast<long long>(i),
                        static_cast<long long>(fileSize),
                        static_cast<long long>(readSize),
                        "unzReadCurrentFile");
            auto endBuffer = std::make_unique<sys::Byte[]>(1);
            while (!bufferQueue.try_push(endBuffer, 0)) { BufferQueue::default_delay(); }
            return;
        }

        while (!bufferQueue.try_push(chunkBuffer, static_cast<size_t>(readSize))) { BufferQueue::default_delay(); }
        i += readSize;
    }
}

bool fs::copy_directory_to_zip(const fslib::Path &source, fs::MiniZip &dest, sys::ProgressTask *task)
{
    const char *ioStatus = strings::get_by_name(strings::names::IO_STATUSES, 1);

    fslib::Directory sourceDir{source};
    if (error::fslib(sourceDir.is_open())) { return false; }

    bool success = true;

    for (const fslib::DirectoryEntry &entry : sourceDir)
    {
        const fslib::Path fullSource{source / entry};
        if (entry.is_directory())
        {
            dest.add_directory(fullSource.string());
            if (!fs::copy_directory_to_zip(fullSource, dest, task)) { success = false; }
        }
        else
        {
            fslib::File sourceFile{fullSource, FsOpenMode_Read};
            const std::string sourceString = fullSource.string();
            const bool newZipFile          = dest.open_new_file(sourceString);
            if (error::fslib(sourceFile.is_open()) || !newZipFile)
            {
                logger::log("fs::copy_directory_to_zip: could not add %s", sourceString.c_str());
                success = false;
                continue;
            }

            const int64_t fileSize = sourceFile.get_size();
            auto sharedData        = std::make_shared<ZipReadStruct>();
            sharedData->source     = &sourceFile;
            auto &bufferQueue      = sharedData->bufferQueue;

            if (task)
            {
                std::string status = stringutil::get_formatted_string(ioStatus, sourceString.c_str());
                task->set_status(status);
                task->reset(static_cast<double>(fileSize));
            }

            // An empty file never waits for the reader, which could then outlive sourceFile.
            if (fileSize > 0) { sys::threadpool::push_job(zip_read_thread_function, sharedData); }
            bool writeFailed{};
            for (int64_t i = 0; i < fileSize;)
            {
                BufferQueue::QueuePair queuePair{};
                while (!bufferQueue.get_front(queuePair)) { BufferQueue::default_delay(); }

                auto &[buffer, bufferSize] = queuePair;
                if (bufferSize == 0) // Reader hit an error.
                {
                    success = false;
                    break;
                }

                // After a failed write, keep draining the queue so the reader can finish before sourceFile is closed.
                if (!writeFailed && !dest.write(buffer.get(), bufferSize))
                {
                    logger::log("fs::copy_directory_to_zip: write failed on %s at offset %lld of %lld",
                                sourceString.c_str(),
                                static_cast<long long>(i),
                                static_cast<long long>(fileSize));
                    writeFailed = true;
                    success     = false;
                }

                i += bufferSize;

                if (task) { task->update_current(static_cast<double>(i)); }
            }
            if (!dest.close_current_file()) { success = false; }
        }
    }

    return success;
}

bool fs::copy_zip_to_directory(fs::MiniUnzip &unzip, const fslib::Path &dest, int64_t journalSize, sys::ProgressTask *task)
{
    if (!unzip.reset()) { return false; }
    const int popTicks          = ui::PopMessageManager::DEFAULT_TICKS;
    const char *popCommitFailed = strings::get_by_name(strings::names::IO_POPS, 0);
    const char *statusTemplate  = strings::get_by_name(strings::names::IO_STATUSES, 2);
    const bool needCommits      = journalSize > 0;
    bool success                = true;

    do {
        if (unzip.get_filename() == fs::NAME_SAVE_META) { continue; }
        else if (unzip.is_directory())
        {
            // Just do this and continue.
            const fslib::Path dirPath{dest / unzip.get_filename()};
            if (error::fslib(fslib::create_directories_recursively(dirPath))) { success = false; }
            continue;
        }

        fslib::Path fullDest{dest / unzip.get_filename()};
        const size_t lastDir = fullDest.find_last_of('/');
        if (lastDir == fullDest.NOT_FOUND)
        {
            success = false;
            continue;
        }

        if (lastDir > 0)
        {
            const fslib::Path dirPath{fullDest.sub_path(lastDir)};
            const bool isValid     = dirPath.is_valid();
            const bool exists      = isValid && fslib::directory_exists(dirPath);
            const bool createError = isValid && !exists && error::fslib(fslib::create_directories_recursively(dirPath));
            bool commitError       = !createError && error::fslib(fslib::commit_data_to_file_system(dirPath.get_device_name()));
            if (isValid && !exists && (createError || commitError))
            {
                success = false;
                continue;
            }
        }

        const int64_t fileSize = unzip.get_uncompressed_size();
        fslib::File destFile{fullDest, FsOpenMode_Create | FsOpenMode_Write, fileSize};
        if (error::fslib(destFile.is_open()))
        {
            logger::log("fs::copy_zip_to_directory: could not create %s (%lld bytes)",
                        fullDest.string().c_str(),
                        static_cast<long long>(fileSize));
            success = false;
            continue;
        }

        if (task)
        {
            std::string status = stringutil::get_formatted_string(statusTemplate, fullDest.get_filename());
            task->set_status(status);
            task->reset(static_cast<double>(fileSize));
        }

        auto sharedData   = std::make_shared<UnzipReadStruct>();
        sharedData->unzip = &unzip;
        auto &bufferQueue = sharedData->bufferQueue;

        int64_t journalCount{};
        bool writeFailed{};
        // An empty file never waits for the reader, which would then read from the next entry instead.
        if (fileSize > 0) { sys::threadpool::push_job(unzip_read_thread_function, sharedData); }
        for (int64_t i = 0; i < fileSize;)
        {
            BufferQueue::QueuePair queuePair{};
            while (!bufferQueue.get_front(queuePair)) { BufferQueue::default_delay(); }

            auto &[buffer, bufferSize] = queuePair;
            if (bufferSize == 0) // Reader hit an error.
            {
                success = false;
                break;
            }

            // After a failed write, keep draining the queue. The reader still owns the ZIP and would block on a full queue.
            if (writeFailed)
            {
                i += bufferSize;
                continue;
            }

            const bool commitNeeded    = needCommits && journalCount + static_cast<int64_t>(bufferSize) >= journalSize;
            if (commitNeeded)
            {
                destFile.close();
                const bool commitError = error::fslib(fslib::commit_data_to_file_system(dest.get_device_name()));
                if (commitError) // To do: How to recover?
                {
                    ui::PopMessageManager::push_message(popTicks, popCommitFailed);
                    success = false;
                }

                destFile.open(fullDest, FsOpenMode_Write);
                destFile.seek(i, destFile.BEGINNING);
                journalCount = 0;
            }

            if (destFile.write(buffer.get(), bufferSize) != static_cast<ssize_t>(bufferSize))
            {
                logger::log("fs::copy_zip_to_directory: write failed on %s at offset %lld of %lld (%s)",
                            fullDest.string().c_str(),
                            static_cast<long long>(i),
                            static_cast<long long>(fileSize),
                            fslib::error::get_string());
                writeFailed = true;
                success     = false;
            }

            i += bufferSize;
            journalCount += bufferSize;

            if (task) { task->update_current(static_cast<double>(i)); }
        }
        destFile.close();

        const bool commitError = needCommits && error::fslib(fslib::commit_data_to_file_system(dest.get_device_name()));
        if (commitError)
        {
            ui::PopMessageManager::push_message(popTicks, popCommitFailed);
            success = false;
        }
    } while (unzip.next_file());

    return success;
}

bool fs::zip_is_intact(fs::MiniUnzip &unzip)
{
    if (!unzip.reset()) { return false; }

    const uint64_t entryCount = unzip.get_entry_count();
    auto buffer               = std::make_unique<sys::Byte[]>(SIZE_UNZIP_BUFFER);
    uint64_t entriesRead{};

    do {
        ssize_t readSize{};
        while ((readSize = unzip.read(buffer.get(), SIZE_UNZIP_BUFFER)) > 0) {}

        // minizip only reports a CRC mismatch when the entry is closed.
        const bool closed = unzip.close_current_file();
        if (readSize < 0 || !closed)
        {
            logger::log("fs::zip_is_intact: %s is damaged", unzip.get_filename());
            return false;
        }
        ++entriesRead;
    } while (unzip.next_file());

    // next_file() can't tell the end of the ZIP from an entry that failed to open.
    return entriesRead == entryCount;
}

bool fs::zip_has_contents(const fslib::Path &zipPath)
{
    fs::MiniUnzip unzip{zipPath};
    if (!unzip.is_open()) { return false; }

    do {
        if (unzip.get_filename() != fs::NAME_SAVE_META) { return true; }
    } while (unzip.next_file());
    return false;
}
