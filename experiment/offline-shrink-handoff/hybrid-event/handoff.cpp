#include "graph/storage/PwriteHelper.hpp"
#include "graph/storage/relocatable/metadata/RelocatableMetadataStore.hpp"

#include <array>
#include <cerrno>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <sys/file.h>
#include <sys/stat.h>

using namespace graph::storage;

namespace {
struct Fd {
 int value;
 explicit Fd(const char *path, int flags) : value(::open(path, flags | O_CLOEXEC)) {
  if (value < 0) throw std::system_error(errno, std::generic_category(), "open");
 }
 ~Fd() { ::close(value); }
 Fd(const Fd&) = delete;
 Fd& operator=(const Fd&) = delete;
};

struct Identity {
 dev_t device;
 ino_t inode;
 off_t length;
 bool operator==(const Identity&) const = default;
};

Identity identity(const Fd &fd) {
 struct stat info {};
 if (::fstat(fd.value, &info) < 0)
  throw std::system_error(errno, std::generic_category(), "fstat");
 if (!S_ISREG(info.st_mode)) throw std::runtime_error("not a regular file");
 return {info.st_dev, info.st_ino, info.st_size};
}

struct Ticket {
 Identity file;
 std::array<SuperblockPair::SlotBytes, 2> slots;
};

std::shared_ptr<StorageIO> readView(const Fd &fd) {
 return std::make_shared<StorageIO>(nullptr, INVALID_FILE_HANDLE, fd.value,
                                   StorageIOAccessMode::SIOAM_READ_ONLY);
}

Ticket inspect(const Fd &fd) {
 auto io = readView(fd);
 SuperblockFile boot(io);
 const auto file = identity(fd);
 auto slots = std::array{boot.readSlot(0), boot.readSlot(1)};
 auto older = SuperblockCodec::decode(slots[0]);
 auto newer = SuperblockCodec::decode(slots[1]);
 if (older.generation > newer.generation) std::swap(older, newer);
 if (older.database_id != newer.database_id || older.data_region_offset != newer.data_region_offset ||
     older.generation.value() + 1 != newer.generation.value())
  throw std::runtime_error("unexpected A/B roots");
 for (const auto &root : {older, newer}) {
  if (!(root.flags & RSS_SUPERBLOCK_FLAG_SCAN_COMPLETE))
   throw std::runtime_error("not SCAN_COMPLETE");
  MetadataPagePoolAllocator pool(io, root, MetadataPagePoolOpenMode::CPOM_ROOT_DISCOVER_ONLY);
  pool.validateReachability(root);
 }
 if (identity(fd) != file || boot.readSlot(0) != slots[0] || boot.readSlot(1) != slots[1])
  throw std::runtime_error("unstable A/B roots");
 if (io->stats().write_bytes || io->stats().sync_calls)
  throw std::runtime_error("read view wrote");
 return {file, slots};
}
}

int main(int argc, char **argv) try {
 if (argc != 3) throw std::runtime_error("usage: handoff PLAN_PATH EXEC_PATH, send one input line after capture");
 const Fd plan(argv[1], O_RDONLY); // Lifetime pins inode; do not reopen it by name.
 const auto ticket = inspect(plan);
 std::cout << "CAPTURED" << std::endl;
 std::string input;
 if (!std::getline(std::cin, input)) throw std::runtime_error("missing continue line");
 const Fd execution(argv[2], O_RDWR); // No native metadata constructor or mutation.
 // Disposable test participants only. Stock ZYX opens do not honor this flock.
 if (::flock(execution.value, LOCK_EX | LOCK_NB)) {
  if (errno == EWOULDBLOCK) { std::cout << "BUSY; no mutable open\n"; return 3; }
  throw std::system_error(errno, std::generic_category(), "disposable fixture fence");
 }
 const auto observed = identity(execution);
 if (observed.device != ticket.file.device || observed.inode != ticket.file.inode) {
  std::cout << "WRONG_FILE; no mutable open\n";
  return 2;
 }
 auto io = readView(execution);
 SuperblockFile boot(io);
 if (observed.length != ticket.file.length || boot.readSlot(0) != ticket.slots[0] ||
     boot.readSlot(1) != ticket.slots[1]) {
  std::cout << "STALE; no mutable open\n";
  return 4;
 }
 try {
  if (inspect(execution).slots != ticket.slots) throw std::runtime_error("unstable rescan");
 } catch (const std::exception &e) {
  std::cout << "UNVERIFIED; no mutable open: " << e.what() << '\n';
  return 5;
 }
 // Continue only with this still-held fd; proof here is identity/root handoff,
 // not admission, complete payload validation, or a product execution lock.
 std::cout << "MATCH; same file and both headers, no mutable open\n";
 return 0;
} catch (const std::exception &e) {
 std::cerr << e.what() << '\n';
 return 1;
}
