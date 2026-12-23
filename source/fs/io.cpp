#include "fs/io.hpp"

#include "BufferQueue.hpp"
#include "error.hpp"
#include "fs/SaveMetaData.hpp"
#include "fslib.hpp"
#include "logging/logger.hpp"
#include "strings/strings.hpp"
#include "stringutil.hpp"
#include "sys/sys.hpp"
#include "ui/PopMessageManager.hpp"

#include <cstring>

namespace
{
    /// @brief Number of buffers before the queue is considered full.
    constexpr int SIZE_QUEUE_LIMIT = 128;

    // Size of buffer shared between threads.
    // constexpr size_t SIZE_FILE_BUFFER = 0x600000;
    // This one is just for testing something.
    constexpr size_t SIZE_FILE_BUFFER = 0x80000;

    // clang-format off
    struct FileThreadStruct : sys::threadpool::DataStruct
    {
        BufferQueue bufferQueue{SIZE_QUEUE_LIMIT};
        fslib::File *source{};
    };
    // clang-format on
} // namespace

static void read_thread_function(sys::threadpool::JobData jobData)
{
    auto castData = std::static_pointer_cast<FileThreadStruct>(jobData);

    auto &bufferQueue      = castData->bufferQueue;
    fslib::File &source    = *castData->source;
    const int64_t fileSize = source.get_size();

    for (int64_t i = 0; i < fileSize;)
    {
        auto chunkBuffer = std::make_unique<sys::Byte[]>(SIZE_FILE_BUFFER);
        const ssize_t readSize = source.read(chunkBuffer.get(), SIZE_FILE_BUFFER);
        if (readSize <= 0)
        {
            // A failed or short read would otherwise loop forever. Log it and push an empty buffer so the writer stops.
            logger::log("fs::copy_file: read failed at offset %lld of %lld (%s)",
                        static_cast<long long>(i),
                        static_cast<long long>(fileSize),
                        fslib::error::get_string());
            auto endBuffer = std::make_unique<sys::Byte[]>(1);
            while (!bufferQueue.try_push(endBuffer, 0)) { BufferQueue::default_delay(); }
            return;
        }

        while (!bufferQueue.try_push(chunkBuffer, static_cast<size_t>(readSize))) { BufferQueue::default_delay(); }
        i += readSize;
    }
}

void fs::copy_file(const fslib::Path &source, const fslib::Path &destination, sys::ProgressTask *task)
{
    const char *statusTemplate = strings::get_by_name(strings::names::IO_STATUSES, 0);

    fslib::File sourceFile{source, FsOpenMode_Read};
    fslib::File destFile{destination, FsOpenMode_Create | FsOpenMode_Write, sourceFile.get_size()};
    if (error::fslib(sourceFile.is_open()) || error::fslib(destFile.is_open())) { return; }

    const int64_t sourceSize = sourceFile.get_size();
    if (task)
    {
        const std::string sourceString = source.string();
        std::string status             = stringutil::get_formatted_string(statusTemplate, sourceString.c_str());
        task->set_status(status);
        task->reset(static_cast<double>(sourceSize));
    }

    auto sharedData    = std::make_shared<FileThreadStruct>();
    sharedData->source = &sourceFile;
    auto &bufferQueue  = sharedData->bufferQueue;

    // An empty file never waits for the reader, which could then outlive sourceFile.
    if (sourceSize > 0) { sys::threadpool::push_job(read_thread_function, sharedData); }
    for (int64_t i = 0; i < sourceSize;)
    {
        BufferQueue::QueuePair queuePair{};
        while (!bufferQueue.get_front(queuePair)) { BufferQueue::default_delay(); }

        auto &[buffer, bufferSize] = queuePair;
        if (bufferSize == 0) { break; } // Reader hit an error.
        destFile.write(buffer.get(), bufferSize);

        i += bufferSize;

        if (task) { task->update_current(static_cast<double>(i)); }
    }
}

bool fs::copy_file_commit(const fslib::Path &source,
                          const fslib::Path &destination,
                          int64_t journalSize,
                          sys::ProgressTask *task)
{
    const int popTicks                     = ui::PopMessageManager::DEFAULT_TICKS;
    const std::string_view popCommitFailed = strings::get_by_name(strings::names::IO_POPS, 0);
    const char *copyingStatus              = strings::get_by_name(strings::names::IO_STATUSES, 0);

    fslib::File sourceFile{source, FsOpenMode_Read};
    fslib::File destFile{destination, FsOpenMode_Create | FsOpenMode_Write, sourceFile.get_size()};
    if (error::fslib(sourceFile.is_open()) || error::fslib(destFile.is_open())) { return false; }

    const int64_t sourceSize = sourceFile.get_size();
    if (task)
    {
        const std::string sourceString = source.string();
        std::string status             = stringutil::get_formatted_string(copyingStatus, sourceString.c_str());
        task->set_status(status);
        task->reset(static_cast<double>(sourceSize));
    }

    auto sharedData    = std::make_shared<FileThreadStruct>();
    sharedData->source = &sourceFile;
    auto &bufferQueue  = sharedData->bufferQueue;

    int64_t journalCount{};
    bool success = true;
    bool writeFailed{};
    // An empty file never waits for the reader, which could then outlive sourceFile.
    if (sourceSize > 0) { sys::threadpool::push_job(read_thread_function, sharedData); }
    for (int64_t i = 0; i < sourceSize;)
    {
        BufferQueue::QueuePair queuePair{};
        while (!bufferQueue.get_front(queuePair)) { BufferQueue::default_delay(); }

        const auto &[buffer, bufferSize] = queuePair;
        if (bufferSize == 0) // Reader hit an error.
        {
            success = false;
            break;
        }

        // After a failed write, keep draining the queue so the reader can finish before sourceFile is closed.
        if (writeFailed)
        {
            i += bufferSize;
            continue;
        }

        const bool needsCommit           = journalCount + static_cast<int64_t>(bufferSize) >= journalSize;
        if (needsCommit)
        {
            destFile.close();
            const bool commitError = error::fslib(fslib::commit_data_to_file_system(destination.get_device_name()));
            // To do: Handle this better. Threads current have no way of communicating errors.
            if (commitError)
            {
                ui::PopMessageManager::push_message(popTicks, popCommitFailed);
                success = false;
            }

            destFile.open(destination, FsOpenMode_Write);
            destFile.seek(i, destFile.BEGINNING);
        }

        if (destFile.write(buffer.get(), bufferSize) != static_cast<ssize_t>(bufferSize))
        {
            logger::log("fs::copy_file_commit: write failed on %s at offset %lld of %lld (%s)",
                        destination.string().c_str(),
                        static_cast<long long>(i),
                        static_cast<long long>(sourceSize),
                        fslib::error::get_string());
            writeFailed = true;
            success     = false;
        }

        i += bufferSize;
        journalCount += bufferSize;
        if (task) { task->update_current(static_cast<double>(i)); }
    }
    destFile.close();

    const bool commitError = error::fslib(fslib::commit_data_to_file_system(destination.get_device_name()));
    if (commitError)
    {
        ui::PopMessageManager::push_message(popTicks, popCommitFailed);
        success = false;
    }

    return success;
}

void fs::copy_directory(const fslib::Path &source, const fslib::Path &destination, sys::ProgressTask *task)
{
    fslib::Directory sourceDir{source};
    if (error::fslib(sourceDir.is_open())) { return; }

    for (const fslib::DirectoryEntry &entry : sourceDir)
    {
        const char *filename = entry.get_filename();
        if (filename == fs::NAME_SAVE_META) { continue; }

        const fslib::Path fullSource{source / filename};
        const fslib::Path fullDest{destination / filename};
        if (entry.is_directory())
        {
            const bool destExists  = fslib::directory_exists(fullDest);
            const bool createError = !destExists && error::fslib(fslib::create_directory(fullDest));
            if (!destExists && createError) { continue; }

            fs::copy_directory(fullSource, fullDest, task);
        }
        else { fs::copy_file(fullSource, fullDest, task); }
    }
}

bool fs::copy_directory_commit(const fslib::Path &source,
                               const fslib::Path &destination,
                               int64_t journalSize,
                               sys::ProgressTask *task)
{
    fslib::Directory sourceDir{source};
    if (error::fslib(sourceDir.is_open())) { return false; }

    bool success = true;

    for (const fslib::DirectoryEntry &entry : sourceDir)
    {
        const char *filename = entry.get_filename();
        if (filename == fs::NAME_SAVE_META) { continue; }

        const fslib::Path fullSource{source / filename};
        const fslib::Path fullDest{destination / filename};
        if (entry.is_directory())
        {
            const bool destExists  = fslib::directory_exists(fullDest);
            const bool createError = !destExists && error::fslib(fslib::create_directory(fullDest));
            const bool commitError =
                !createError && error::fslib(fslib::commit_data_to_file_system(fullDest.get_device_name()));
            if (!destExists && (createError || commitError))
            {
                success = false;
                continue;
            }

            if (!fs::copy_directory_commit(fullSource, fullDest, journalSize, task)) { success = false; }
        }
        else if (!fs::copy_file_commit(fullSource, fullDest, journalSize, task)) { success = false; }
    }

    return success;
}
