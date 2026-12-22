#include "treeimage.h"

#include "hookcontext.h"
#include "usvfs_version.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace usvfs::treeimage
{

namespace
{

  constexpr char Magic[8]        = {'U', 'S', 'V', 'T', 'R', 'E', 'E', '1'};
  constexpr DWORD ChunkSize      = 1024 * 1024;
  constexpr USHORT XpressHuffman = 4;  // COMPRESSION_FORMAT_XPRESS_HUFF
  constexpr USHORT Lznt1         = 2;  // the only one Wine has
  constexpr size_t MaxTreeSize   = size_t(1) << 31;

  struct FileHeader
  {
    char magic[8];
    char version[64];
    DWORD moduleTime;
    DWORD moduleSize;
    BYTE id[IdSize];
    ULONGLONG treeSize[2];
    USHORT format;
    USHORT reserved[3];
  };

  struct ChunkHeader
  {
    // 0 for a chunk of zeros, which is not stored; the size of the chunk when it is
    // stored as it is
    DWORD stored;
    DWORD size;
    ULONGLONG sum;
  };

  class File
  {
  public:
    explicit File(HANDLE h) : m_Handle(h) {}
    File(const File&)            = delete;
    File& operator=(const File&) = delete;
    ~File() { close(); }

    void close()
    {
      if (valid()) {
        CloseHandle(m_Handle);
        m_Handle = INVALID_HANDLE_VALUE;
      }
    }

    bool valid() const { return m_Handle != INVALID_HANDLE_VALUE; }
    HANDLE get() const { return m_Handle; }

    bool write(const void* data, DWORD size)
    {
      DWORD written = 0;
      return WriteFile(m_Handle, data, size, &written, nullptr) && written == size;
    }

    bool read(void* data, DWORD size)
    {
      DWORD got = 0;
      return ReadFile(m_Handle, data, size, &got, nullptr) && got == size;
    }

  private:
    HANDLE m_Handle;
  };

  using WorkSpaceSize = LONG(NTAPI*)(USHORT, PULONG, PULONG);
  using Compress = LONG(NTAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, ULONG, PULONG,
                                PVOID);
  using DecompressEx = LONG(NTAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG,
                                    PVOID);
  using Decompress = LONG(NTAPI*)(USHORT, PUCHAR, ULONG, PUCHAR, ULONG, PULONG);

  template <class F>
  F ntdll(const char* name)
  {
    return reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
  }

  ULONGLONG sumOf(const BYTE* data, size_t size)
  {
    ULONGLONG h = size;
    size_t i    = 0;
    for (; i + 8 <= size; i += 8) {
      ULONGLONG w;
      std::memcpy(&w, data + i, 8);
      h = (h ^ w) * 0x9E3779B97F4A7C15ull;
      h ^= h >> 32;
    }
    for (; i < size; ++i) {
      h = (h ^ data[i]) * 0x9E3779B97F4A7C15ull;
    }
    return h;
  }

  bool isZero(const BYTE* data, size_t size)
  {
    return size == 0 || (data[0] == 0 && std::memcmp(data, data + 1, size - 1) == 0);
  }

  FileHeader makeHeader(const BYTE (&id)[IdSize])
  {
    FileHeader header{};
    std::memcpy(header.magic, Magic, sizeof(Magic));
    strncpy_s(header.version, USVFS_VERSION_STRING, _TRUNCATE);
    std::memcpy(header.id, id, IdSize);

    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&makeHeader), &self)) {
      const auto* base = reinterpret_cast<const BYTE*>(self);
      const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      const auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
      header.moduleTime = nt->FileHeader.TimeDateStamp;
      header.moduleSize = nt->OptionalHeader.SizeOfImage;
    }
    return header;
  }

  // unused is the part of the tree whose content means nothing: it is not read, which
  // would only bring its pages into memory
  bool writeTree(File& out, const BYTE* data, size_t size,
                 std::pair<size_t, size_t> unused, USHORT format,
                 const volatile LONG* cancel)
  {
    const auto compress = ntdll<Compress>("RtlCompressBuffer");
    std::vector<BYTE> workspace;
    if (format != 0) {
      ULONG compressSize = 0, fragmentSize = 0;
      ntdll<WorkSpaceSize>("RtlGetCompressionWorkSpaceSize")(format, &compressSize,
                                                             &fragmentSize);
      workspace.resize(compressSize);
    }

    std::vector<BYTE> packed(ChunkSize);
    for (size_t at = 0; at < size; at += ChunkSize) {
      if (cancel != nullptr && *cancel != 0) {
        return false;
      }
      const BYTE* chunk = data + at;
      const DWORD n = static_cast<DWORD>(std::min<size_t>(ChunkSize, size - at));

      ChunkHeader header{0, n, 0};
      const BYTE* stored = nullptr;
      const bool isUnused  = at >= unused.first && at + n <= unused.second;
      if (!isUnused && !isZero(chunk, n)) {
        header.sum    = sumOf(chunk, n);
        header.stored = n;
        stored        = chunk;
        ULONG packedSize = 0;
        if (format != 0 &&
            compress(format, const_cast<PUCHAR>(chunk), n, packed.data(),
                     static_cast<ULONG>(packed.size()), 4096, &packedSize,
                     workspace.data()) == 0 &&
            packedSize > 0 && packedSize < n) {
          header.stored = packedSize;
          stored        = packed.data();
        }
      }
      if (!out.write(&header, sizeof(header)) ||
          (header.stored != 0 && !out.write(stored, header.stored))) {
        return false;
      }
    }
    return true;
  }

  struct Chunk
  {
    ChunkHeader header;
    const BYTE* data;
    size_t target;
  };

  // the chunks of a tree at a place in the file, which ends after them; false when they
  // are not all there
  bool listChunks(const BYTE*& at, const BYTE* end, size_t treeSize,
                  std::vector<Chunk>& chunks)
  {
    for (size_t target = 0; target < treeSize; target += ChunkSize) {
      Chunk chunk{};
      if (static_cast<size_t>(end - at) < sizeof(ChunkHeader)) {
        return false;
      }
      std::memcpy(&chunk.header, at, sizeof(ChunkHeader));
      at += sizeof(ChunkHeader);
      if (chunk.header.size != std::min<size_t>(ChunkSize, treeSize - target) ||
          chunk.header.stored > chunk.header.size ||
          static_cast<size_t>(end - at) < chunk.header.stored) {
        return false;
      }
      chunk.data   = at;
      chunk.target = target;
      at += chunk.header.stored;
      chunks.push_back(chunk);
    }
    return true;
  }

  // puts the chunks in a new block, whose pages are zeros
  bool unpack(const std::vector<Chunk>& chunks, USHORT format, BYTE* block)
  {
    const auto decompressEx = ntdll<DecompressEx>("RtlDecompressBufferEx");
    const auto decompress   = ntdll<Decompress>("RtlDecompressBuffer");
    ULONG compressSize = 0, fragmentSize = 0;
    if (format != 0) {
      ntdll<WorkSpaceSize>("RtlGetCompressionWorkSpaceSize")(format, &compressSize,
                                                             &fragmentSize);
    }

    std::atomic<size_t> next{0};
    std::atomic<bool> good{true};
    const auto work = [&] {
      std::vector<BYTE> workspace(std::max(compressSize, fragmentSize));
      for (size_t i = next++; i < chunks.size() && good; i = next++) {
        const Chunk& chunk = chunks[i];
        BYTE* target       = block + chunk.target;
        const DWORD size   = chunk.header.size;
        if (chunk.header.stored == 0) {
          // the pages are zeros, except where making the block wrote: at its ends
          if (i == 0 || i + 1 == chunks.size()) {
            std::memset(target, 0, size);
          }
          continue;
        }
        if (chunk.header.stored == size) {
          std::memcpy(target, chunk.data, size);
        } else {
          ULONG got = 0;
          auto* in  = const_cast<PUCHAR>(chunk.data);
          LONG res  = -1;
          if (format == XpressHuffman && decompressEx != nullptr) {
            res = decompressEx(format, target, size, in, chunk.header.stored, &got,
                               workspace.data());
          } else if (format == Lznt1 && decompress != nullptr) {
            res = decompress(format, target, size, in, chunk.header.stored, &got);
          }
          if (res != 0 || got != size) {
            good = false;
            break;
          }
        }
        if (sumOf(target, size) != chunk.header.sum) {
          good = false;
        }
      }
    };

    std::vector<std::thread> threads;
    const size_t count = std::min<size_t>(
        {4, std::max(1u, std::thread::hardware_concurrency()), chunks.size()});
    for (size_t i = 1; i < count; ++i) {
      threads.emplace_back(work);
    }
    work();
    for (std::thread& t : threads) {
      t.join();
    }
    return good;
  }

}  // namespace

bool save(HookContext& context, const wchar_t* file, const BYTE (&id)[IdSize],
          const volatile LONG* cancel)
{
  FileHeader header = makeHeader(id);

  const std::pair<size_t, size_t> unused[2] = {context.redirectionTable().unusedRange(),
                                               context.inverseTable().unusedRange()};

  void* data[2]  = {};
  size_t size[2] = {};
  context.redirectionTable().getBuffer(data[0], size[0]);
  context.inverseTable().getBuffer(data[1], size[1]);
  header.treeSize[0] = size[0];
  header.treeSize[1] = size[1];

  if (const auto workSpace =
          ntdll<WorkSpaceSize>("RtlGetCompressionWorkSpaceSize");
      workSpace != nullptr && ntdll<Compress>("RtlCompressBuffer") != nullptr) {
    ULONG compressSize = 0, fragmentSize = 0;
    for (const USHORT format : {XpressHuffman, Lznt1}) {
      const bool canRead = format == Lznt1
                               ? ntdll<Decompress>("RtlDecompressBuffer") != nullptr
                               : ntdll<DecompressEx>("RtlDecompressBufferEx") != nullptr;
      if (canRead && workSpace(format, &compressSize, &fragmentSize) == 0) {
        header.format = format;
        break;
      }
    }
  }

  const std::wstring partial = std::wstring(file) + L".part";
  bool good                  = false;
  {
    File out(CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr));
    good = out.valid() && out.write(&header, sizeof(header));
    for (int i = 0; good && i < 2; ++i) {
      good = writeTree(out, static_cast<const BYTE*>(data[i]), size[i], unused[i],
                       header.format, cancel);
    }
  }
  good = good && MoveFileExW(partial.c_str(), file, MOVEFILE_REPLACE_EXISTING);
  if (!good) {
    DeleteFileW(partial.c_str());
  }
  return good;
}

bool load(HookContext& context, const wchar_t* file, const BYTE (&id)[IdSize])
{
  File in(CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                      FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
  LARGE_INTEGER fileSize{};
  if (!in.valid() || !GetFileSizeEx(in.get(), &fileSize) ||
      fileSize.QuadPart < static_cast<LONGLONG>(sizeof(FileHeader)) ||
      static_cast<ULONGLONG>(fileSize.QuadPart) > MaxTreeSize) {
    return false;
  }

  FileHeader header{};
  if (!in.read(&header, sizeof(header))) {
    return false;
  }
  FileHeader wanted  = makeHeader(id);
  wanted.treeSize[0] = header.treeSize[0];
  wanted.treeSize[1] = header.treeSize[1];
  wanted.format      = header.format;
  if (std::memcmp(&header, &wanted, sizeof(header)) != 0 ||
      header.treeSize[0] == 0 || header.treeSize[1] == 0 ||
      header.treeSize[0] > MaxTreeSize || header.treeSize[1] > MaxTreeSize) {
    return false;
  }

  std::vector<BYTE> packed(static_cast<size_t>(fileSize.QuadPart) - sizeof(header));
  for (size_t at = 0; at < packed.size();) {
    const DWORD n =
        static_cast<DWORD>(std::min<size_t>(16 * 1024 * 1024, packed.size() - at));
    if (!in.read(packed.data() + at, n)) {
      return false;
    }
    at += n;
  }
  in.close();

  std::vector<Chunk> chunks[2];
  const BYTE* at        = packed.data();
  const BYTE* const end = at + packed.size();
  for (int i = 0; i < 2; ++i) {
    if (!listChunks(at, end, static_cast<size_t>(header.treeSize[i]), chunks[i])) {
      return false;
    }
  }
  if (at != end) {
    return false;
  }

  // the small one first: when the other then fails, it is emptied, as the caller links
  // everything again
  const auto fill = [&](int i) {
    return [&, i](void* block) {
      return unpack(chunks[i], header.format, static_cast<BYTE*>(block));
    };
  };
  if (!context.inverseTable().replaceWithImage(static_cast<size_t>(header.treeSize[1]),
                                               fill(1))) {
    return false;
  }
  if (!context.redirectionTable().replaceWithImage(
          static_cast<size_t>(header.treeSize[0]), fill(0))) {
    context.inverseTable().clear();
    return false;
  }
  context.updateParameters();
  return true;
}

}  // namespace usvfs::treeimage
