#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string_view>

extern "C" {
#include <moonlight-common-c/src/Clipboard.h>
}

#include "src/clipboard_file_store.h"
#include "src/crypto.h"
#include "src/utility.h"
#include "src/uuid.h"

namespace {
  namespace fs = std::filesystem;

  constexpr char canonical_manifest_hex[] =
#include "../../third-party/moonlight-common-c/tests/fixtures/ClipboardManifestV1.inc"
    ;

  std::uint8_t hex_nibble(char value) {
    if (value >= '0' && value <= '9') {
      return static_cast<std::uint8_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
      return static_cast<std::uint8_t>(value - 'a' + 10);
    }
    throw std::invalid_argument("invalid canonical manifest hex");
  }

  std::vector<std::uint8_t> canonical_manifest() {
    const std::string_view encoded {canonical_manifest_hex};
    if (encoded.size() % 2 != 0) {
      throw std::invalid_argument("odd canonical manifest hex length");
    }

    std::vector<std::uint8_t> decoded(encoded.size() / 2);
    for (std::size_t index = 0; index < decoded.size(); ++index) {
      decoded[index] = static_cast<std::uint8_t>(
        (hex_nibble(encoded[index * 2]) << 4) |
        hex_nibble(encoded[index * 2 + 1])
      );
    }
    return decoded;
  }

  class ClipboardFileStoreTest: public testing::Test {
  protected:
    void SetUp() override {
      clipboard_file_store::clear_for_tests();
      source_root = fs::temp_directory_path() /
                    ("sunshine-clipboard-test-" +
                     uuid_util::uuid_t::generate().string());
      fs::create_directories(source_root / "folder" / "empty");
      std::ofstream(
        source_root / "folder" / "hello.txt",
        std::ios::binary
      ) << "hello";
    }

    void TearDown() override {
      clipboard_file_store::clear_for_tests();
      std::error_code error;
      fs::remove_all(source_root, error);
    }

    fs::path source_root;
  };

  struct regular_file_t {
    std::uint32_t index {UINT32_MAX};
    std::uint64_t size {};
  };

  regular_file_t first_regular_file(
    const std::vector<std::uint8_t> &manifest
  ) {
    LI_CLIPBOARD_FILE_MANIFEST_HEADER header;
    if (!LiDecodeClipboardFileManifestHeader(
          manifest.data(),
          manifest.size(),
          &header
        )) {
      return {};
    }

    std::size_t offset = LI_CLIPBOARD_FILE_MANIFEST_HEADER_SIZE;
    for (std::uint32_t index = 0; index < header.entryCount; ++index) {
      LI_CLIPBOARD_FILE_MANIFEST_ENTRY entry;
      if (!LiDecodeClipboardFileManifestEntry(
            manifest.data(),
            manifest.size(),
            &offset,
            &entry
          )) {
        return {};
      }
      if (entry.type == LI_CLIPBOARD_FILE_TYPE_REGULAR) {
        return {.index = index, .size = entry.size};
      }
    }
    return {};
  }
}  // namespace

TEST_F(ClipboardFileStoreTest, PreservesCanonicalManifestThroughRemoteRequest) {
  constexpr std::uint64_t origin = 9;
  auto remote = clipboard_file_store::register_remote_offer(
    origin,
    "canonical"
  );
  ASSERT_TRUE(remote.ok) << remote.error;

  auto pending = std::async(std::launch::async, [&]() {
    return clipboard_file_store::get_manifest(remote.id, origin);
  });
  auto request = clipboard_file_store::poll_remote_request(
    remote.id,
    origin,
    1
  );
  ASSERT_TRUE(request.found) << request.error;
  ASSERT_EQ(
    request.kind,
    clipboard_file_store::request_kind_e::manifest
  );

  const auto manifest = canonical_manifest();
  ASSERT_TRUE(LiIsValidClipboardFileManifest(
    manifest.data(),
    manifest.size()
  ));
  const auto digest = crypto::hash(std::string_view {
    reinterpret_cast<const char *>(manifest.data()),
    manifest.size()
  });
  auto fulfilled = clipboard_file_store::fulfill_remote_request(
    remote.id,
    origin,
    request.request_id,
    manifest,
    digest
  );
  ASSERT_TRUE(fulfilled.ok) << fulfilled.error;
  ASSERT_EQ(
    pending.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );

  auto received = pending.get();
  ASSERT_TRUE(received.ok) << received.error;
  EXPECT_EQ(received.bytes, manifest);
  EXPECT_EQ(received.sha256, digest);
}

TEST_F(ClipboardFileStoreTest, RegistersLocalOfferWithoutScanning) {
  const auto missing = source_root / "not-yet-present";
  auto offer = clipboard_file_store::register_local_offer(
    {missing},
    10,
    "lazy"
  );
  ASSERT_TRUE(offer.ok) << offer.error;

  auto manifest = clipboard_file_store::get_manifest(offer.id, 10);
  EXPECT_FALSE(manifest.ok);
  EXPECT_FALSE(manifest.error.empty());

  std::ofstream(missing, std::ios::binary) << "created after copy";
  manifest = clipboard_file_store::get_manifest(offer.id, 10);
  ASSERT_TRUE(manifest.ok) << manifest.error;
  EXPECT_TRUE(LiIsValidClipboardFileManifest(
    manifest.bytes.data(),
    manifest.bytes.size()
  ));
}

TEST_F(ClipboardFileStoreTest, TransfersManifestAndChunksOnDemand) {
  constexpr std::uint64_t host_origin = 11;
  constexpr std::uint64_t client_origin = 22;
  auto local = clipboard_file_store::register_local_offer(
    {source_root / "folder"},
    client_origin,
    "local"
  );
  ASSERT_TRUE(local.ok) << local.error;

  EXPECT_FALSE(clipboard_file_store::get_manifest(
                 local.id,
                 host_origin
  )
                 .ok);
  auto local_manifest = clipboard_file_store::get_manifest(
    local.id,
    client_origin
  );
  ASSERT_TRUE(local_manifest.ok) << local_manifest.error;
  ASSERT_TRUE(LiIsValidClipboardFileManifest(
    local_manifest.bytes.data(),
    local_manifest.bytes.size()
  ));

  LI_CLIPBOARD_FILE_MANIFEST_HEADER header;
  ASSERT_TRUE(LiDecodeClipboardFileManifestHeader(
    local_manifest.bytes.data(),
    local_manifest.bytes.size(),
    &header
  ));
  EXPECT_EQ(header.entryCount, 3);
  EXPECT_EQ(header.fileCount, 1);
  EXPECT_EQ(header.totalFileBytes, 5);

  auto remote = clipboard_file_store::register_remote_offer(
    client_origin,
    "remote"
  );
  ASSERT_TRUE(remote.ok) << remote.error;
  ASSERT_TRUE(clipboard_file_store::resolve_remote_offer(
                remote.id,
                client_origin
  )
                .ok);

  auto pending_manifest = std::async(std::launch::async, [&]() {
    return clipboard_file_store::get_manifest(
      remote.id,
      client_origin
    );
  });
  auto manifest_request = clipboard_file_store::poll_remote_request(
    remote.id,
    client_origin,
    1
  );
  ASSERT_TRUE(manifest_request.found) << manifest_request.error;
  EXPECT_EQ(
    manifest_request.kind,
    clipboard_file_store::request_kind_e::manifest
  );
  auto manifest_fulfilled =
    clipboard_file_store::fulfill_remote_request(
      remote.id,
      client_origin,
      manifest_request.request_id,
      local_manifest.bytes,
      local_manifest.sha256
    );
  ASSERT_TRUE(manifest_fulfilled.ok) << manifest_fulfilled.error;
  ASSERT_EQ(
    pending_manifest.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );
  auto remote_manifest = pending_manifest.get();
  ASSERT_TRUE(remote_manifest.ok) << remote_manifest.error;
  EXPECT_EQ(remote_manifest.bytes, local_manifest.bytes);

  const auto file = first_regular_file(remote_manifest.bytes);
  ASSERT_NE(file.index, UINT32_MAX);
  auto pending_chunk = std::async(std::launch::async, [&]() {
    return clipboard_file_store::read_chunk(
      remote.id,
      client_origin,
      file.index,
      0,
      static_cast<std::size_t>(file.size)
    );
  });
  auto chunk_request = clipboard_file_store::poll_remote_request(
    remote.id,
    client_origin,
    1
  );
  ASSERT_TRUE(chunk_request.found) << chunk_request.error;
  EXPECT_EQ(
    chunk_request.kind,
    clipboard_file_store::request_kind_e::chunk
  );
  EXPECT_EQ(chunk_request.file_index, file.index);
  EXPECT_EQ(chunk_request.offset, 0);
  EXPECT_EQ(chunk_request.length, file.size);

  auto source_chunk = clipboard_file_store::read_chunk(
    local.id,
    client_origin,
    file.index,
    chunk_request.offset,
    chunk_request.length
  );
  ASSERT_TRUE(source_chunk.ok) << source_chunk.error;
  auto chunk_fulfilled =
    clipboard_file_store::fulfill_remote_request(
      remote.id,
      client_origin,
      chunk_request.request_id,
      source_chunk.bytes,
      source_chunk.sha256
    );
  ASSERT_TRUE(chunk_fulfilled.ok) << chunk_fulfilled.error;

  ASSERT_EQ(
    pending_chunk.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );
  auto received = pending_chunk.get();
  ASSERT_TRUE(received.ok) << received.error;
  EXPECT_EQ(
    std::string(received.bytes.begin(), received.bytes.end()),
    "hello"
  );
}

TEST_F(ClipboardFileStoreTest, ReleasesLocalOfferWithAuthorizedClient) {
  constexpr std::uint64_t host_origin = 51;
  constexpr std::uint64_t client_origin = 52;
  auto local = clipboard_file_store::register_local_offer(
    {source_root / "folder"},
    client_origin,
    "client-bound"
  );
  ASSERT_TRUE(local.ok) << local.error;

  clipboard_file_store::release_origin(host_origin);
  EXPECT_TRUE(clipboard_file_store::get_manifest(
                local.id,
                client_origin
  )
                .ok);

  clipboard_file_store::release_origin(client_origin);
  EXPECT_FALSE(clipboard_file_store::get_manifest(
                 local.id,
                 client_origin
  )
                 .ok);
}

TEST_F(ClipboardFileStoreTest, BoundsSourcesPerAuthorizedOrigin) {
  constexpr std::uint64_t client_origin = 61;
  std::vector<std::string> ids;
  for (std::size_t index = 0;
       index < clipboard_file_store::max_sources_per_origin;
       ++index) {
    auto offer = clipboard_file_store::register_local_offer(
      {source_root / "folder"},
      client_origin,
      "bounded-" + std::to_string(index)
    );
    ASSERT_TRUE(offer.ok) << offer.error;
    ids.push_back(std::move(offer.id));
  }

  auto overflow = clipboard_file_store::register_local_offer(
    {source_root / "folder"},
    client_origin,
    "bounded-overflow"
  );
  EXPECT_FALSE(overflow.ok);
  EXPECT_EQ(overflow.error, "source_limit");

  EXPECT_FALSE(clipboard_file_store::release_local_source(
                 ids.front(),
                 client_origin + 1
  )
                 .ok);
  ASSERT_TRUE(clipboard_file_store::release_local_source(
                ids.front(),
                client_origin
  )
                .ok);
  EXPECT_TRUE(clipboard_file_store::register_local_offer(
                {source_root / "folder"},
                client_origin,
                "bounded-after-release"
  )
                .ok);
}

TEST_F(ClipboardFileStoreTest, ReleasesEitherSourceDirectionThroughSharedApi) {
  constexpr std::uint64_t origin = 62;
  auto local = clipboard_file_store::register_local_offer(
    {source_root / "folder"},
    origin,
    "shared-release-local"
  );
  auto remote = clipboard_file_store::register_remote_offer(
    origin,
    "shared-release-remote"
  );
  ASSERT_TRUE(local.ok) << local.error;
  ASSERT_TRUE(remote.ok) << remote.error;

  EXPECT_FALSE(clipboard_file_store::release_source(
                 local.id,
                 origin + 1
  )
                 .ok);
  ASSERT_TRUE(clipboard_file_store::release_source(
                local.id,
                origin
  )
                .ok);
  ASSERT_TRUE(clipboard_file_store::release_source(
                remote.id,
                origin
  )
                .ok);

  EXPECT_FALSE(clipboard_file_store::get_manifest(local.id, origin).ok);
  EXPECT_FALSE(clipboard_file_store::resolve_remote_offer(remote.id, origin).ok);
  EXPECT_TRUE(clipboard_file_store::release_source(local.id, origin).ok);
  EXPECT_TRUE(clipboard_file_store::release_source(remote.id, origin).ok);
}

TEST_F(ClipboardFileStoreTest, RejectsWrongOriginAndUnsolicitedResponses) {
  auto remote = clipboard_file_store::register_remote_offer(32, "remote");
  ASSERT_TRUE(remote.ok);

  EXPECT_FALSE(clipboard_file_store::resolve_remote_offer(
                 remote.id,
                 99
  )
                 .ok);
  EXPECT_TRUE(clipboard_file_store::resolve_remote_offer(
                remote.id,
                32
  )
                .ok);
  EXPECT_FALSE(clipboard_file_store::get_manifest(remote.id, 99).ok);

  clipboard_file_store::digest_t digest {};
  EXPECT_FALSE(clipboard_file_store::fulfill_remote_request(
                 remote.id,
                 32,
                 "not-a-request",
                 {1},
                 digest
  )
                 .ok);

  auto pending = std::async(std::launch::async, [&]() {
    return clipboard_file_store::get_manifest(remote.id, 32);
  });
  auto request = clipboard_file_store::poll_remote_request(
    remote.id,
    32,
    1
  );
  ASSERT_TRUE(request.found);
  auto rejected = clipboard_file_store::fail_remote_request(
    remote.id,
    32,
    request.request_id,
    "source_unavailable"
  );
  ASSERT_TRUE(rejected.ok) << rejected.error;
  ASSERT_EQ(
    pending.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );
  auto failed_manifest = pending.get();
  EXPECT_FALSE(failed_manifest.ok);
  EXPECT_EQ(failed_manifest.error, "source_unavailable");

  auto retry = std::async(std::launch::async, [&]() {
    return clipboard_file_store::get_manifest(remote.id, 32);
  });
  request = clipboard_file_store::poll_remote_request(
    remote.id,
    32,
    1
  );
  ASSERT_TRUE(request.found);
  EXPECT_EQ(
    request.kind,
    clipboard_file_store::request_kind_e::manifest
  );
  auto local = clipboard_file_store::register_local_offer(
    {source_root / "folder"},
    31,
    "retry-source"
  );
  ASSERT_TRUE(local.ok) << local.error;
  auto local_manifest = clipboard_file_store::get_manifest(local.id, 31);
  ASSERT_TRUE(local_manifest.ok) << local_manifest.error;
  auto fulfilled = clipboard_file_store::fulfill_remote_request(
    remote.id,
    32,
    request.request_id,
    local_manifest.bytes,
    local_manifest.sha256
  );
  ASSERT_TRUE(fulfilled.ok) << fulfilled.error;
  ASSERT_EQ(
    retry.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );
  EXPECT_TRUE(retry.get().ok);

  clipboard_file_store::release_origin(32);
  EXPECT_FALSE(clipboard_file_store::resolve_remote_offer(
                 remote.id,
                 32
  )
                 .ok);
}

TEST_F(ClipboardFileStoreTest, AppliesBackpressureToPendingChunkRequests) {
  constexpr std::uint64_t origin = 72;
  auto local = clipboard_file_store::register_local_offer(
    {source_root / "folder"},
    origin,
    "backpressure-local"
  );
  ASSERT_TRUE(local.ok) << local.error;
  auto local_manifest = clipboard_file_store::get_manifest(local.id, origin);
  ASSERT_TRUE(local_manifest.ok) << local_manifest.error;
  const auto file = first_regular_file(local_manifest.bytes);
  ASSERT_NE(file.index, UINT32_MAX);

  auto remote = clipboard_file_store::register_remote_offer(
    origin,
    "backpressure-remote"
  );
  ASSERT_TRUE(remote.ok) << remote.error;
  auto pending_manifest = std::async(std::launch::async, [&]() {
    return clipboard_file_store::get_manifest(remote.id, origin);
  });
  auto manifest_request = clipboard_file_store::poll_remote_request(
    remote.id,
    origin,
    1
  );
  ASSERT_TRUE(manifest_request.found) << manifest_request.error;
  ASSERT_TRUE(clipboard_file_store::fulfill_remote_request(
                remote.id,
                origin,
                manifest_request.request_id,
                local_manifest.bytes,
                local_manifest.sha256
  )
                .ok);
  ASSERT_TRUE(pending_manifest.get().ok);

  std::vector<std::future<clipboard_file_store::chunk_result_t>> pending;
  pending.reserve(
    clipboard_file_store::max_pending_requests_per_source
  );
  for (std::size_t index = 0;
       index < clipboard_file_store::max_pending_requests_per_source;
       ++index) {
    pending.push_back(std::async(std::launch::async, [&]() {
      return clipboard_file_store::read_chunk(
        remote.id,
        origin,
        file.index,
        0,
        static_cast<std::size_t>(file.size)
      );
    }));
    auto request = clipboard_file_store::poll_remote_request(
      remote.id,
      origin,
      1
    );
    ASSERT_TRUE(request.found) << request.error;
  }

  auto overflow = std::async(std::launch::async, [&]() {
    return clipboard_file_store::read_chunk(
      remote.id,
      origin,
      file.index,
      0,
      static_cast<std::size_t>(file.size)
    );
  });
  ASSERT_EQ(
    overflow.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );
  auto overflow_result = overflow.get();
  EXPECT_FALSE(overflow_result.ok);
  EXPECT_EQ(overflow_result.error, "backpressure");

  ASSERT_TRUE(clipboard_file_store::release_remote_source(
                remote.id,
                origin
  )
                .ok);
  for (auto &request : pending) {
    ASSERT_EQ(
      request.wait_for(std::chrono::seconds(1)),
      std::future_status::ready
    );
    EXPECT_FALSE(request.get().ok);
  }
}

TEST_F(ClipboardFileStoreTest, ReleasingRemoteOfferWakesLongPoll) {
  auto remote = clipboard_file_store::register_remote_offer(42, "remote");
  ASSERT_TRUE(remote.ok) << remote.error;

  auto poll = std::async(std::launch::async, [&]() {
    return clipboard_file_store::poll_remote_request(
      remote.id,
      42,
      clipboard_file_store::poll_timeout_seconds
    );
  });

  EXPECT_FALSE(clipboard_file_store::release_remote_source(
                 remote.id,
                 99
  )
                 .ok);
  auto released = clipboard_file_store::release_remote_source(
    remote.id,
    42
  );
  ASSERT_TRUE(released.ok) << released.error;
  ASSERT_EQ(
    poll.wait_for(std::chrono::seconds(1)),
    std::future_status::ready
  );
  auto result = poll.get();
  EXPECT_FALSE(result.found);
  EXPECT_EQ(result.error, "not_found");

  // Release is idempotent so cancellation retries are harmless.
  EXPECT_TRUE(clipboard_file_store::release_remote_source(
                remote.id,
                42
  )
                .ok);
}

TEST_F(ClipboardFileStoreTest, ContinuousReaderSeeksAndRevokes) {
  auto source = clipboard_file_store::register_local_offer({source_root / "folder" / "hello.txt"}, 77, "stream");
  ASSERT_TRUE(source.ok);
  auto manifest = clipboard_file_store::get_manifest(source.id, 77);
  ASSERT_TRUE(manifest.ok);
  auto file = first_regular_file(manifest.bytes);
  EXPECT_THROW(clipboard_file_store::open_file(source.id, 78, file.index, 0), std::runtime_error);
  EXPECT_THROW(clipboard_file_store::open_file(source.id, 77, file.index, 6), std::runtime_error);
  auto reader = clipboard_file_store::open_file(source.id, 77, file.index, 0);
  EXPECT_EQ(reader->size(), 5);
  char bytes[8] {};
  EXPECT_EQ(reader->read(bytes, 2), 2);
  EXPECT_EQ(std::string(bytes, 2), "he");
  reader->seek(1);
  EXPECT_EQ(reader->read(bytes, 8), 4);
  EXPECT_EQ(std::string(bytes, 4), "ello");
  EXPECT_EQ(reader->read(bytes, 8), 0);
  clipboard_file_store::release_origin(77);
  EXPECT_THROW(reader->read(bytes, 1), std::runtime_error);
}

TEST_F(ClipboardFileStoreTest, ContinuousReaderRejectsChangedSource) {
  auto path = source_root / "folder" / "hello.txt";
  auto source = clipboard_file_store::register_local_offer({path}, 77, "changed");
  ASSERT_TRUE(source.ok);
  auto manifest = clipboard_file_store::get_manifest(source.id, 77);
  ASSERT_TRUE(manifest.ok);
  auto file = first_regular_file(manifest.bytes);
  std::ofstream(path, std::ios::binary) << "changed size";
  EXPECT_THROW(clipboard_file_store::open_file(source.id, 77, file.index, 0), std::runtime_error);
}

TEST_F(ClipboardFileStoreTest, ContinuousReaderSupportsEmptyFile) {
  auto path = source_root / "zero";
  std::ofstream(path).close();
  auto source = clipboard_file_store::register_local_offer({path}, 77, "empty-stream");
  ASSERT_TRUE(source.ok);
  auto manifest = clipboard_file_store::get_manifest(source.id, 77);
  ASSERT_TRUE(manifest.ok);
  auto file = first_regular_file(manifest.bytes);
  auto reader = clipboard_file_store::open_file(source.id, 77, file.index, 0);
  char value;
  EXPECT_EQ(reader->size(), 0);
  EXPECT_EQ(reader->read(&value, 1), 0);
}

#ifdef _WIN32
TEST_F(ClipboardFileStoreTest, ContinuousReaderPreventsConcurrentWriter) {
  auto path = source_root / "folder" / "hello.txt";
  auto source = clipboard_file_store::register_local_offer({path}, 77, "locked-stream");
  ASSERT_TRUE(source.ok);
  auto manifest = clipboard_file_store::get_manifest(source.id, 77);
  auto file = first_regular_file(manifest.bytes);
  auto reader = clipboard_file_store::open_file(source.id, 77, file.index, 0);
  std::ofstream writer(path, std::ios::binary);
  EXPECT_FALSE(writer.is_open());
  reader.reset();
  writer.open(path, std::ios::binary);
  EXPECT_TRUE(writer.is_open());
}
#endif

TEST_F(ClipboardFileStoreTest, StreamingHandleBudgetIsReleased) {
  auto source = clipboard_file_store::register_local_offer({source_root / "folder" / "hello.txt"}, 77, "stream-budget");
  auto manifest = clipboard_file_store::get_manifest(source.id, 77);
  auto file = first_regular_file(manifest.bytes);
  std::vector<std::unique_ptr<clipboard_file_store::file_reader>> readers;
  for (int i = 0; i < 4; ++i) {
    readers.push_back(clipboard_file_store::open_file(source.id, 77, file.index, 0));
  }
  EXPECT_THROW(clipboard_file_store::open_file(source.id, 77, file.index, 0), std::runtime_error);
  readers.pop_back();
  EXPECT_NO_THROW(clipboard_file_store::open_file(source.id, 77, file.index, 0));
}
