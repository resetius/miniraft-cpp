#include "persist.h"
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <iostream>

#include <fcntl.h>
#include <unistd.h>

namespace {
// Metadata without a snapshot keeps the original size and layout.
constexpr std::streamoff LegacyStateSize = sizeof(uint64_t) * 2 + sizeof(uint32_t);
constexpr std::streamoff SnapshotStateSize = LegacyStateSize + sizeof(uint64_t) * 2;
// The next metadata is written here and renamed over the state file.
constexpr const char* TemporarySuffix = ".tmp";

bool SyncFd(int fd)
{
#ifdef F_FULLFSYNC
    // On macOS fsync does not flush the drive cache; some file systems lack F_FULLFSYNC.
    if (::fcntl(fd, F_FULLFSYNC) == 0) {
        return true;
    }
    if (errno != ENOTSUP && errno != EINVAL) {
        return false;
    }
#endif
    return ::fsync(fd) == 0;
}

// Also for a directory, to make the names in it durable.
bool SyncPath(const std::string& path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool synced = SyncFd(fd);
    return ::close(fd) == 0 && synced;
}
}

TDiskState::TDiskState(const std::string& name, uint32_t id)
    : Name(name)
    , Id(id)
{
    const auto statePath = Path("state", 0);
    const auto files = Files();
    const bool existing = std::filesystem::exists(statePath);
    if (!existing && files.empty()) {
        Entries = Open(Path("entries", 0), true);
        Index = Open(Path("index", 0), true);
        SyncDirectory("Cannot create Raft storage");
        Commit();
        return;
    }
    // Never turn a partially missing store into a fresh Raft voter.
    if (!existing) {
        throw std::runtime_error("Incomplete Raft storage: " + name);
    }
    auto state = Open(statePath, false);

    state.seekg(0, std::ios::end);
    const auto size = state.tellg();
    if (size != LegacyStateSize && size != SnapshotStateSize) {
        throw std::runtime_error("Invalid Raft metadata size: " + statePath);
    }
    state.seekg(0);
    if (!state.read(reinterpret_cast<char*>(&LastLogIndex), sizeof(LastLogIndex)) ||
        !state.read(reinterpret_cast<char*>(&CurrentTerm), sizeof(CurrentTerm)) ||
        !state.read(reinterpret_cast<char*>(&VotedFor), sizeof(VotedFor)) || CurrentTerm == 0) {
        throw std::runtime_error("Invalid Raft metadata: " + statePath);
    }
    if (size == SnapshotStateSize && (
        !state.read(reinterpret_cast<char*>(&SnapshotIndex), sizeof(SnapshotIndex)) ||
        !state.read(reinterpret_cast<char*>(&SnapshotTerm), sizeof(SnapshotTerm)) ||
        !SnapshotIndex || SnapshotIndex > LastLogIndex || !SnapshotTerm || SnapshotTerm > CurrentTerm)) {
        throw std::runtime_error("Invalid Raft snapshot metadata: " + statePath);
    }

    const auto entriesPath = Path("entries", SnapshotIndex);
    const auto indexPath = Path("index", SnapshotIndex);
    if (!std::filesystem::exists(entriesPath) || !std::filesystem::exists(indexPath) ||
        (SnapshotIndex && !std::filesystem::exists(Path("snapshot", SnapshotIndex)))) {
        throw std::runtime_error("Incomplete Raft storage: " + name);
    }
    Entries = Open(entriesPath, false);
    Index = Open(indexPath, false);

    Index.seekg(0, std::ios::end);
    const auto indexSize = Index.tellg();
    if (indexSize < 0 || LastLogIndex - SnapshotIndex > uint64_t(indexSize) / sizeof(uint64_t)) {
        throw std::runtime_error("Truncated Raft index: " + indexPath);
    }
    // Validate the entire selected prefix, not only its last entry. Trailing
    // bytes can be left by logical truncation and are deliberately ignored.
    uint64_t expectedOffset = 0;
    LastLogTerm = SnapshotTerm;
    for (uint64_t i = SnapshotIndex + 1; i <= LastLogIndex; ++i) {
        uint64_t offset;
        Index.seekg((i - SnapshotIndex - 1) * sizeof(offset));
        if (!Index.read(reinterpret_cast<char*>(&offset), sizeof(offset)) || offset != expectedOffset) {
            throw std::runtime_error("Invalid Raft log offset: " + indexPath);
        }
        auto entry = Get(i);
        if (entry->Term < LastLogTerm) {
            throw std::runtime_error("Decreasing Raft log terms: " + entriesPath);
        }
        expectedOffset += entry->Len;
        LastLogTerm = entry->Term;
    }
    GetSnapshot(); // validates the image against the metadata
    // A restart can follow a rename whose directory sync failed or never ran: make the
    // state durable before acting on it.
    SyncDirectory("Cannot sync Raft storage");

    // Left by a snapshot publication that a crash interrupted before or after its commit.
    for (const auto& [path, snapshotIndex] : files) {
        if (snapshotIndex != SnapshotIndex) {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    }
    // Left by a metadata write that a crash interrupted before its rename: never state.
    std::error_code ignored;
    std::filesystem::remove(statePath + TemporarySuffix, ignored);
}

std::string TDiskState::Path(const std::string& kind, uint64_t snapshotIndex) const
{
    auto path = Name + "." + kind + "." + std::to_string(Id);
    if (snapshotIndex) {
        path += "." + std::to_string(snapshotIndex);
    }
    return path;
}

std::vector<std::pair<std::string, uint64_t>> TDiskState::Files() const
{
    // Every log and snapshot file of this store with the snapshot index in its name.
    namespace fs = std::filesystem;
    const fs::path base(Name);
    const auto directory = base.has_parent_path() ? base.parent_path() : fs::path(".");
    std::vector<std::pair<std::string, uint64_t>> files;
    std::error_code error;
    for (const auto& file : fs::directory_iterator(directory, error)) {
        const auto filename = file.path().filename().string();
        for (const std::string kind : {"entries", "index", "snapshot"}) {
            const auto prefix = base.filename().string() + "." + kind + "." + std::to_string(Id);
            if (filename.compare(0, prefix.size(), prefix) != 0) {
                continue;
            }
            const std::string_view rest = std::string_view(filename).substr(prefix.size());
            uint64_t snapshotIndex = 0;
            if (!rest.empty() &&
                std::from_chars(rest.data() + 1, rest.data() + rest.size(), snapshotIndex).ec != std::errc{}) {
                continue;
            }
            // Only the names this store writes: not "raft.entries.1.07", for example.
            if (fs::path(Path(kind, snapshotIndex)).filename() != filename) {
                continue;
            }
            files.emplace_back(file.path().string(), snapshotIndex);
        }
    }
    return files;
}

std::fstream TDiskState::Open(const std::string& name, bool create)
{
    if (create) {
        std::ofstream file(name, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot create file: " + name);
    }
    std::fstream file(name, std::ios::in | std::ios::out | std::ios::binary);
    // An open failure must never fall back to truncating an existing file.
    if (!file) throw std::runtime_error("Cannot open file: " + name);
    return file;
}

[[noreturn]] void TDiskState::Fail(const char* message) const
{
    // Report to the embedder. A failed write also stops TRaft until a restart;
    // what happens to the process is the embedder's policy.
    throw std::runtime_error(message);
}

// A stream has no descriptor: flush it, then fsync the file through its path.
void TDiskState::Sync(std::fstream& file, const std::string& path, const char* message) const
{
    file.flush();
    if (!file || !SyncPath(path)) {
        Fail(message);
    }
}

// Names created or renamed in the directory are durable only after this.
void TDiskState::SyncDirectory(const char* message) const
{
    const auto directory = std::filesystem::path(Path("state", 0)).parent_path();
    if (!SyncPath(directory.empty() ? "." : directory.string())) {
        Fail(message);
    }
}

TMessageHolder<TMessage> TDiskState::Read() const
{
    const auto start = Entries.tellg();
    Entries.seekg(0, std::ios::end);
    const auto end = Entries.tellg();
    if (start < 0 || end < start || end - start < std::streamoff(sizeof(TLogEntry))) {
        Fail("Truncated Raft log entry");
    }
    Entries.seekg(start);
    uint32_t type, len;
    if (!Entries.read(reinterpret_cast<char*>(&type), sizeof(type)) ||
        !Entries.read(reinterpret_cast<char*>(&len), sizeof(len)) ||
        type != uint32_t(EMessageType::LOG_ENTRY) || len < sizeof(TLogEntry) ||
        uint64_t(len) > uint64_t(end - start)) {
        Fail("Invalid Raft log entry header");
    }
    // Bound the allocation and subtraction by the validated file extent.
    auto message = NewHoldedMessage<TMessage>(type, len);
    if (!Entries.read(reinterpret_cast<char*>(message->Value), len - sizeof(TMessage))) {
        Fail("Cannot read Raft log entry");
    }
    const auto term = message.Cast<TLogEntry>()->Term;
    if (!term || term > CurrentTerm) {
        Fail("Raft log term outside current term range");
    }
    return message;
}

void TDiskState::Write(TMessageHolder<TMessage> message)
{
    if (!Entries.write(reinterpret_cast<const char*>(message.Mes), message->Len)) {
        Fail("Cannot write Raft log entry");
    }
}

void TDiskState::RemoveLast()
{
    if (LastLogIndex > SnapshotIndex) {
        const auto previousTerm = LastLogIndex - 1 == SnapshotIndex ? SnapshotTerm : Get(LastLogIndex - 1)->Term;
        --LastLogIndex;
        LastLogTerm = previousTerm;
        // Not buffered: the next Append overwrites the removed entry in place, so the
        // metadata on disk must stop counting it first, or a crash could mix two logs.
        Commit();
    }
}

void TDiskState::Append(TMessageHolder<TLogEntry> entry)
{
    uint64_t offset = 0;
    if (Get(LastLogIndex)) {
        offset = Entries.tellg();
    }
    // In particular, after truncation to zero the stream may still point into
    // the old suffix. Always position the output explicitly.
    Entries.seekp(offset);
    Write(entry);
    Index.seekp((LastLogIndex - SnapshotIndex) * sizeof(offset));
    if (!Index.write(reinterpret_cast<const char*>(&offset), sizeof(offset))) {
        Fail("Cannot write Raft log index");
    }
    // Buffered until Commit.
    LogChanged = true;
    LastLogTerm = entry->Term;
    ++LastLogIndex;
}

TMessageHolder<TLogEntry> TDiskState::Get(int64_t index) const
{
    if (index > LastLogIndex || index <= int64_t(SnapshotIndex)) return {};
    uint64_t offset;
    Index.seekg((index - SnapshotIndex - 1) * sizeof(offset));
    if (!Index.read(reinterpret_cast<char*>(&offset), sizeof(offset))) {
        Fail("Cannot read Raft log index");
    }
    Entries.seekg(0, std::ios::end);
    const auto end = Entries.tellg();
    if (end < 0 || offset > uint64_t(end)) {
        Fail("Raft log offset outside file");
    }
    Entries.seekg(offset);
    return Read().Cast<TLogEntry>();
}

void TDiskState::Commit()
{
    // The log before the metadata that counts it.
    if (LogChanged) {
        Sync(Entries, Path("entries", SnapshotIndex), "Cannot sync Raft log");
        Sync(Index, Path("index", SnapshotIndex), "Cannot sync Raft log");
        LogChanged = false;
    }
    // The commit point. A crash leaves either the old or the new metadata: the new copy
    // is durable before the rename, and the directory sync makes the rename durable.
    char data[SnapshotStateSize];
    size_t size = 0;
    auto put = [&](const auto& value) {
        std::memcpy(data + size, &value, sizeof(value));
        size += sizeof(value);
    };
    put(LastLogIndex);
    put(CurrentTerm);
    put(VotedFor);
    if (SnapshotIndex) {
        put(SnapshotIndex);
        put(SnapshotTerm);
    }
    const auto path = Path("state", 0);
    const auto temporary = path + TemporarySuffix;
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        Fail("Cannot write Raft metadata");
    }
    const bool written = ::write(fd, data, size) == ssize_t(size) && SyncFd(fd);
    if (::close(fd) != 0 || !written) {
        Fail("Cannot write Raft metadata");
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0) {
        Fail("Cannot publish Raft metadata");
    }
    SyncDirectory("Cannot publish Raft metadata");
}

TMessageHolder<TInstallSnapshotRequest> TDiskState::GetSnapshot() const
{
    if (!SnapshotIndex) {
        return {};
    }
    // The image is stored as its header frame followed by its record frames.
    std::ifstream file(Path("snapshot", SnapshotIndex), std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    file.seekg(0);
    if (!file || size < 0) {
        Fail("Cannot open Raft snapshot");
    }
    uint64_t remaining = size;
    auto read = [&](uint32_t type, bool header) {
        uint32_t frame[2];
        if (remaining < sizeof(frame) || !file.read(reinterpret_cast<char*>(frame), sizeof(frame)) ||
            frame[0] != type || frame[1] > remaining ||
            (header ? frame[1] != sizeof(TInstallSnapshotRequest) : frame[1] < sizeof(TLogEntry))) {
            Fail("Invalid Raft snapshot frame");
        }
        remaining -= frame[1];
        auto message = NewHoldedMessage<TMessage>(frame[0], frame[1]);
        if (!file.read(message->Value, frame[1] - sizeof(TMessage))) {
            Fail("Cannot read Raft snapshot");
        }
        return message;
    };
    auto snapshot = read(uint32_t(EMessageType::INSTALL_SNAPSHOT_REQUEST), true).Cast<TInstallSnapshotRequest>();
    if (snapshot->LastIncludedIndex != SnapshotIndex || snapshot->LastIncludedTerm != SnapshotTerm ||
        uint64_t(snapshot->Nentries) * sizeof(TLogEntry) > remaining) {
        Fail("Raft snapshot does not match metadata");
    }
    snapshot.InitPayload(snapshot->Nentries);
    for (uint32_t i = 0; i < snapshot->Nentries; ++i) {
        snapshot.Payload[i] = read(uint32_t(EMessageType::LOG_ENTRY), false);
    }
    if (remaining) {
        Fail("Trailing bytes in Raft snapshot");
    }
    return snapshot;
}

void TDiskState::InstallSnapshot(TMessageHolder<TInstallSnapshotRequest> snapshot)
{
    const auto index = snapshot->LastIncludedIndex;
    const auto term = snapshot->LastIncludedTerm;
    if (index <= SnapshotIndex || !term || term > CurrentTerm) {
        throw std::invalid_argument("Invalid Raft snapshot boundary");
    }
    const bool retain = index <= LastLogIndex && LogTerm(index) == term;
    // Files named by the new index become current only when Commit publishes it.
    auto image = Open(Path("snapshot", index), true);
    const auto header = NewHoldedMessage(TMessageEx{}, TInstallSnapshotRequest{
        .LastIncludedIndex = index,
        .LastIncludedTerm = term,
        .Nentries = snapshot.PayloadSize,
        .Done = 1,
    });
    image.write(reinterpret_cast<const char*>(header.Mes), header->Len);
    for (uint32_t i = 0; i < snapshot.PayloadSize; ++i) {
        const auto& record = snapshot.Payload[i];
        image.write(reinterpret_cast<const char*>(record.Mes), record->Len);
    }
    Sync(image, Path("snapshot", index), "Cannot write Raft snapshot");
    auto entries = Open(Path("entries", index), true);
    auto offsets = Open(Path("index", index), true);
    uint64_t offset = 0;
    for (auto i = index + 1; retain && i <= LastLogIndex; ++i) {
        auto entry = Get(i);
        entries.write(reinterpret_cast<const char*>(entry.Mes), entry->Len);
        offsets.write(reinterpret_cast<const char*>(&offset), sizeof(offset));
        offset += entry->Len;
    }
    Sync(entries, Path("entries", index), "Cannot write Raft log");
    Sync(offsets, Path("index", index), "Cannot write Raft log");
    SyncDirectory("Cannot write Raft log");

    const auto previous = SnapshotIndex;
    Entries = std::move(entries);
    Index = std::move(offsets);
    if (!retain) {
        LastLogIndex = index;
        LastLogTerm = term;
    }
    SnapshotIndex = index;
    SnapshotTerm = term;
    Commit();
    // The new generation is durable and current: only now may the old one go.
    for (const std::string kind : {"entries", "index", "snapshot"}) {
        std::error_code ignored;
        std::filesystem::remove(Path(kind, previous), ignored);
    }
}
