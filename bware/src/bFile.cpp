// Native Windows backing for the actual bOpen/read/service boundary.
// The existing physical range owner is preserved; no PS2 SDK body or layout
// is asserted by these host adaptation methods.
#include "bware/inc/bFile.hpp"
#include "bware/inc/bWare.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#if defined(__vita__)
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#endif

#if defined(__PPU__)
// PS3 bring-up counters, read by the host's watchdog.
std::atomic<int> hp2ReadsBegun{0},hp2ReadsEnded{0};
#endif

namespace hp2 {

namespace {
void logPhysicalFile(const char* event,const std::filesystem::path& path,
    std::uint64_t offset,std::uint64_t bytes,std::int64_t transferred=-1) noexcept
{
    try {
        const auto name=path.u8string();
        char detail[1536]{};
        std::snprintf(detail,sizeof(detail),"path=\"%.1100s\" offset=%llu bytes=%llu transferred=%lld",
            name.c_str(),static_cast<unsigned long long>(offset),
            static_cast<unsigned long long>(bytes),static_cast<long long>(transferred));
        platform::RecordSessionEvent(event,detail);
    } catch (...) {} // Logging must not alter the physical I/O result.
}
}

#if defined(__vita__)
RandomAccessFile::RandomAccessFile(std::filesystem::path path) : path_(std::move(path)) {
    const auto name = path_.string();
    SceIoStat status{};
    Require(sceIoGetstat(name.c_str(), &status) >= 0 && SCE_S_ISREG(status.st_mode),
            "Not a regular file: " + path_.u8string());
    size_ = static_cast<std::uint64_t>(status.st_size);
    descriptor_ = sceIoOpen(name.c_str(), SCE_O_RDONLY, 0);
    Require(descriptor_ >= 0, "Cannot open: " + path_.u8string());
    logPhysicalFile("file.open",path_,0,size_);
}

RandomAccessFile::~RandomAccessFile() {
    if (descriptor_ >= 0) sceIoClose(descriptor_);
}

void RandomAccessFile::Read(std::uint64_t offset, void* buffer, std::size_t length) const {
    if (!Inside(offset,length,size_))logPhysicalFile("file.read.invalid_range",path_,offset,length);
    Require(Inside(offset, length, size_), "Read beyond end of: " + path_.u8string());
    auto* destination = static_cast<std::uint8_t*>(buffer);
    std::size_t done = 0;
    while (done < length) {
        const auto chunk = static_cast<SceSize>(std::min<std::size_t>(length - done, 1u << 24));
        const int read = sceIoPread(descriptor_, destination + done, chunk,
                                    static_cast<SceOff>(offset + done));
        if (read <= 0) {
            logPhysicalFile("file.read.short",path_,offset,length,static_cast<std::int64_t>(done));
            Require(false, "Short read: " + path_.u8string());
        }
        done += static_cast<std::size_t>(read);
    }
}
#else
RandomAccessFile::RandomAccessFile(std::filesystem::path path) : path_(std::move(path)) {
    Require(std::filesystem::is_regular_file(path_), "Not a regular file: " + path_.u8string());
    size_ = std::filesystem::file_size(path_);
    stream_.open(path_, std::ios::binary);
    Require(stream_.is_open(), "Cannot open: " + path_.u8string());
    logPhysicalFile("file.open",path_,0,size_);
}

RandomAccessFile::~RandomAccessFile() = default;

void RandomAccessFile::Read(std::uint64_t offset, void* buffer, std::size_t length) const {
    if (!Inside(offset,length,size_))logPhysicalFile("file.read.invalid_range",path_,offset,length);
    Require(Inside(offset, length, size_), "Read beyond end of: " + path_.u8string());
    Require(length <= static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()),
            "Read too large");
    Require(offset <= static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()),
            "File offset does not fit streamoff");
    if (length == 0) return;
    std::lock_guard<std::mutex> guard(lock_);
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!stream_)logPhysicalFile("file.read.seek_failed",path_,offset,length);
    Require(static_cast<bool>(stream_), "Seek failed: " + path_.u8string());
    stream_.read(static_cast<char*>(buffer), static_cast<std::streamsize>(length));
    if (stream_.gcount()!=static_cast<std::streamsize>(length))
        logPhysicalFile("file.read.short",path_,offset,length,stream_.gcount());
    Require(stream_.gcount() == static_cast<std::streamsize>(length),
            "Short read: " + path_.u8string());
}
#endif

FileRange::FileRange(std::shared_ptr<RandomAccessFile> file,
                     std::uint64_t offset, std::uint64_t size)
    : file_(std::move(file)), offset_(offset), size_(size) {
    Require(file_ != nullptr && Inside(offset_, size_, file_->Size()),
            "Invalid bounded file range");
}

std::vector<std::uint8_t> FileRange::Read(std::uint64_t offset, std::size_t length) const {
    Require(Valid(), "File range not initialized");
    Require(Inside(offset, length, size_), "Out-of-bounds range read");
    std::vector<std::uint8_t> bytes(length);
    Read(offset, bytes.data(), length);
    return bytes;
}

void FileRange::Read(std::uint64_t offset, void* buffer, std::size_t length) const {
    Require(Valid(), "File range not initialized");
    Require(Inside(offset, length, size_), "Out-of-bounds range read");
    file_->Read(offset_ + offset, buffer, length);
}

FileRange FileRange::Subrange(std::uint64_t offset, std::uint64_t length) const {
    Require(Valid() && Inside(offset, length, size_), "Invalid subrange");
    return FileRange(file_, offset_ + offset, length);
}

void FileRange::SaveTo(const std::filesystem::path& filename) const {
    Require(Valid(), "File range not initialized");
    Require(!std::filesystem::exists(filename) || std::filesystem::is_regular_file(filename),
            "Destination is not a normal file");
    if (filename.has_parent_path()) std::filesystem::create_directories(filename.parent_path());
    // Write to temporary sibling, then replace. Source data is never mutated.
    auto temporary = filename;
    temporary += ".partial";
    Require(!std::filesystem::exists(filename), "Destination already exists: " + filename.u8string());
    Require(!std::filesystem::exists(temporary), "Temporary output already exists: " + temporary.u8string());
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    Require(output.is_open(), "Cannot create destination: " + temporary.u8string());
    try {
        std::array<std::uint8_t, 1 << 20> buffer{};
        for (std::uint64_t pos = 0; pos < size_;) {
            const auto batch = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size_ - pos));
            Read(pos, buffer.data(), batch);
            output.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(batch));
            Require(static_cast<bool>(output), "Write failed: " + temporary.u8string());
            pos += batch;
        }
        output.close();
        Require(static_cast<bool>(output), "Close failed: " + temporary.u8string());
        // No rename over existing destination: prevents accidental loss of user data.
        Require(!std::filesystem::exists(filename), "Destination already exists: " + filename.u8string());
        std::filesystem::rename(temporary, filename);
    } catch (...) {
        output.close();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw;
    }
}

std::uint64_t FileRange::Fnv1a64() const {
    Require(Valid(), "File range not initialized");
    std::array<std::uint8_t, 1 << 20> buffer{};
    std::uint64_t hash = 14695981039346656037ull;
    for (std::uint64_t pos = 0; pos < size_;) {
        const auto batch = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size_ - pos));
        Read(pos, buffer.data(), batch);
        for (std::size_t i = 0; i < batch; ++i) {
            hash = (hash ^ buffer[i]) * 1099511628211ull;
        }
        pos += batch;
    }
    return hash;
}

std::string NormalizePath(const std::string& logicalName) {
    Require(!logicalName.empty(), "Empty logical path");
    Require(logicalName[0] != '/' && logicalName[0] != '\\', "Absolute logical path rejected");
    std::vector<std::string> segments;
    std::string segment;
    auto push = [&] {
        if (segment.empty() || segment == ".") { segment.clear(); return; }
        Require(segment != "..", "Parent traversal rejected");
        const auto semicolon = segment.rfind(';');
        if (semicolon != std::string::npos && semicolon + 1 < segment.size()) {
            if (std::all_of(segment.begin() + static_cast<std::ptrdiff_t>(semicolon + 1), segment.end(),
                            [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                segment.erase(semicolon);
            }
        }
        Require(segment.find(':') == std::string::npos, "Drive specifier rejected");
        for (char& c : segment) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        segments.push_back(segment);
        segment.clear();
    };
    for (const unsigned char c : logicalName) {
        Require(c >= 0x20 && c != 0x7F, "Invalid control character in logical path");
        if (c == '/' || c == '\\') push();
        else segment.push_back(static_cast<char>(c));
    }
    push();
    Require(!segments.empty(), "Empty normalized logical path");
    std::string result;
    for (const auto& part : segments) {
        if (!result.empty()) result += '/';
        result += part;
    }
    return result;
}

std::uint32_t PathHash(const std::string& logicalName) {
    const auto logicalPath = NormalizePath(logicalName);
    std::string archiveName = logicalPath;
    for (char& character : archiveName)
        if (character == '/') character = '\\';
    // File names are normalized before hashing.
    return hashString(archiveName.c_str());
}

} // namespace hp2

#include <condition_variable>
#include <deque>
#include <exception>
#include <list>
#include <mutex>
#include <thread>

namespace hp2 {

// Physical reads run on one reader thread that lives as long as the runtime. A thread
// (std::async) per read is not usable on the PS3: each one, and each future's shared
// state, takes lv2 kernel objects that PSL1GHT never releases, and after ~2000 reads
// (one intro movie) locking failed with EINVAL and the game terminated.
class FileReadOperation final {
    friend class FileIoRuntime;
    FileIoRuntime* owner{};
    FileReadState state{FileReadState::Pending}; // owner thread only
    FileRange range;
    std::uint64_t offset{};
    void* destination{};
    std::size_t bytes{};
    bool finished{};              // guarded by Storage::mutex
    std::exception_ptr failure;   // written before finished is set
};

struct FileIoRuntime::Storage {
    std::list<std::shared_ptr<FileReadOperation>> ordered; // owner thread: completion order
    std::mutex mutex;
    std::condition_variable work,done;
    std::deque<std::shared_ptr<FileReadOperation>> queue;  // guarded by mutex
    bool stop{};
    std::thread reader;

    void Run()
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            work.wait(lock,[this] {return stop || !queue.empty();});
            if (queue.empty())return;
            const auto operation=queue.front();queue.pop_front();
            lock.unlock();
            std::exception_ptr failure;
            try {
#if defined(__PPU__)
                // PS3 bring-up trace: background reads are where the first frame stops.
                char detail[96];
                std::snprintf(detail,sizeof(detail),"offset=%llu bytes=%llu",
                    static_cast<unsigned long long>(operation->offset),
                    static_cast<unsigned long long>(operation->bytes));
                ++hp2ReadsBegun;
                platform::RecordSessionEvent("io.read.begin",detail);
                operation->range.Read(operation->offset,operation->destination,operation->bytes);
                ++hp2ReadsEnded;
                platform::RecordSessionEvent("io.read.end",detail);
#else
                operation->range.Read(operation->offset,operation->destination,operation->bytes);
#endif
            } catch (...) {
                failure=std::current_exception();
            }
            lock.lock();
            operation->failure=failure;
            operation->finished=true;
            done.notify_all();
        }
    }
};

FileIoRuntime::FileIoRuntime():storage_(std::make_unique<Storage>())
{
    auto* storage=storage_.get();
    storage->reader=std::thread([storage] {storage->Run();});
}

FileIoRuntime::~FileIoRuntime()
{
    // Every queued read finishes before its destination can be released.
    while (!storage_->ordered.empty()) {
        const auto operation=storage_->ordered.front();
        try {Wait(operation);} catch (...) {storage_->ordered.pop_front();}
    }
    {
        std::lock_guard<std::mutex> lock(storage_->mutex);
        storage_->stop=true;
    }
    storage_->work.notify_all();
    if (storage_->reader.joinable())storage_->reader.join();
}

std::shared_ptr<FileReadOperation> FileIoRuntime::Read(const FileRange& range,
    std::uint64_t offset,void* destination,std::size_t bytes)
{
    Require(range.Valid() && (destination || !bytes) && Inside(offset,bytes,range.Size()),
        "Physical async read has an invalid owner, destination or file extent");
    auto operation=std::make_shared<FileReadOperation>();operation->owner=this;
    operation->range=range;operation->offset=offset;
    operation->destination=destination;operation->bytes=bytes;
    // Completion is published only after the reader's destination writes are
    // synchronized through the storage mutex.
    {
        std::lock_guard<std::mutex> lock(storage_->mutex);
        storage_->queue.push_back(operation);
    }
    storage_->work.notify_one();
    storage_->ordered.push_back(operation);
    return operation;
}

void FileIoRuntime::Service()
{
    while (!storage_->ordered.empty()) {
        auto& operation=*storage_->ordered.front();
        std::exception_ptr failure;
        {
            std::lock_guard<std::mutex> lock(storage_->mutex);
            if (!operation.finished)break;
            failure=operation.failure;
        }
        operation.state=failure ? FileReadState::Failed : FileReadState::Complete;
        storage_->ordered.pop_front();
    }
}

void FileIoRuntime::Wait(const std::shared_ptr<FileReadOperation>& operation)
{
    Require(operation && operation->owner==this,"Async file operation belongs to another SDK owner");
    while (operation->state==FileReadState::Pending) {
        Require(!storage_->ordered.empty(),"Pending physical read has no scheduled SDK job");
        const auto front=storage_->ordered.front();
        {
            std::unique_lock<std::mutex> lock(storage_->mutex);
            storage_->done.wait(lock,[&front] {return front->finished;});
        }
        Service();
    }
}

FileReadState FileIoRuntime::State(const std::shared_ptr<FileReadOperation>& operation) const
{
    Require(operation && operation->owner==this,"Async file operation has no matching SDK owner");
    return operation->state;
}

bool FileIoRuntime::Empty() const noexcept {return storage_->ordered.empty();}

} // namespace hp2
