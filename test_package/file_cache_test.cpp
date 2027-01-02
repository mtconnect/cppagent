//
// Copyright 2009-2026, AMT – The Association For Manufacturing Technology (“AMT”)
// All rights reserved.
//
//    Licensed under the Apache License, Version 2.0 (the "License");
//    you may not use this file except in compliance with the License.
//    You may obtain a copy of the License at
//
//       http://www.apache.org/licenses/LICENSE-2.0
//
//    Unless required by applicable law or agreed to in writing, software
//    distributed under the License is distributed on an "AS IS" BASIS,
//    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//    See the License for the specific language governing permissions and
//    limitations under the License.
//

// Ensure that gtest is the first header otherwise Windows raises an error
#include <gtest/gtest.h>
// Keep this comment to keep gtest.h above. (clang-format off/on is not working here!)

#include <boost/algorithm/string.hpp>
#include <boost/asio.hpp>

#include <barrier>
#include <cstdio>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>

#include "mtconnect/sink/rest_sink/file_cache.hpp"

#ifndef _WINDOWS
#include <sys/time.h>
#endif

using namespace std;
using namespace mtconnect;
using namespace mtconnect::sink::rest_sink;

// main
int main(int argc, char* argv[])
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

class FileCacheTest : public testing::Test
{
protected:
  void SetUp() override
  {
    m_cache = make_unique<FileCache>();

    // ctest runs every test in its own process, in parallel. The compression tests create, remove,
    // and touch files, so each test gets its own copy of the source in a unique directory.
    namespace fs = std::filesystem;
    std::random_device random;
    const auto name =
        "file_cache_test_" + std::to_string(random()) + "_" + std::to_string(random());
    const fs::path directory = fs::temp_directory_path() / name;
    ASSERT_TRUE(fs::create_directory(directory));
    m_gzipDir = fs::canonical(directory);

    // Put the source in the past so a newly compressed file is always newer than it.
    const fs::path source = m_gzipDir / "zipped_file.txt";
    fs::copy_file(fs::path(TEST_RESOURCE_DIR) / "zipped_file.txt", source);
    fs::last_write_time(source, fs::file_time_type::clock::now() - 2s);
  }

  void TearDown() override
  {
    // Wait for the compression pool to finish before removing its files.
    m_cache.reset();
    if (!m_gzipDir.empty())
    {
      std::error_code ec;
      std::filesystem::remove_all(m_gzipDir, ec);
    }
  }

  std::filesystem::path m_gzipDir;
  unique_ptr<FileCache> m_cache;
};

static CachedFilePtr waitForGzip(FileCache& cache)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  do
  {
    auto file = cache.getFile("/resources/zipped_file.txt", "gzip, deflate"s);
    if (file && file->m_pathGz)
      return file;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  } while (std::chrono::steady_clock::now() < deadline);

  return nullptr;
}

TEST_F(FileCacheTest, finds_registered_files_by_uri)
{
  string uri("/schemas");

  // Register a file with the agent.
  auto list = m_cache->registerDirectory(uri, TEST_RESOURCE_DIR "/schemas", "1.7");

  ASSERT_TRUE(m_cache->hasFile("/schemas/MTConnectDevices_1.7.xsd"));
  auto file = m_cache->getFile("/schemas/MTConnectDevices_1.7.xsd");
  ASSERT_TRUE(file);
  EXPECT_EQ("text/xml", file->m_mimeType);
}

TEST_F(FileCacheTest, returns_icon_mime_type_for_ico_extension)
{
  // Register a file with the agent.
  auto list = m_cache->registerDirectory("/styles", TEST_RESOURCE_DIR "/styles", "1.7");

  auto file = m_cache->getFile("/styles/favicon.ico");
  ASSERT_TRUE(file);
  EXPECT_EQ("image/x-icon", file->m_mimeType);
}

TEST_F(FileCacheTest, verify_large_files_are_not_cached)
{
  // Make a cache that can only hold 1024 byte files
  m_cache = make_unique<FileCache>(1024);

  m_cache->addDirectory("/schemas", TEST_RESOURCE_DIR "/schemas", "none.xsd");
  m_cache->addDirectory("/styles", TEST_RESOURCE_DIR "/styles", "none.css");

  ASSERT_FALSE(m_cache->hasFile("/schemas/MTConnectDevices_1.7.xsd"));
  auto file = m_cache->getFile("/schemas/MTConnectDevices_1.7.xsd");
  ASSERT_TRUE(file);
  ASSERT_FALSE(file->m_cached);
  ASSERT_LT(0, file->m_size);
  ASSERT_TRUE(m_cache->hasFile("/schemas/MTConnectDevices_1.7.xsd"));

  auto css = m_cache->getFile("/styles/Streams.css");
  ASSERT_TRUE(css);
  ASSERT_TRUE(css->m_cached);
}

TEST_F(FileCacheTest, base_directory_should_redirect)
{
  m_cache->addDirectory("/app", TEST_RESOURCE_DIR "/schemas", "index.html");
  auto file = m_cache->getFile("/app");
  ASSERT_TRUE(file);
  ASSERT_EQ("/app/index.html", file->m_redirect);
  ASSERT_TRUE(m_cache->hasFile("/app"));
  ASSERT_TRUE(std::string_view(file->m_buffer).starts_with("<html>"));

  auto file2 = m_cache->getFile("/app");
  ASSERT_TRUE(file);
  ASSERT_EQ("/app/index.html", file2->m_redirect);
  ASSERT_TRUE(m_cache->hasFile("/app"));
  ASSERT_TRUE(std::string_view(file->m_buffer).starts_with("<html>"));
}

TEST_F(FileCacheTest, rejects_paths_outside_configured_directory)
{
  m_cache->addDirectory("/schemas", TEST_RESOURCE_DIR "/schemas", "index.html");

  EXPECT_FALSE(m_cache->getFile("/schemas/../styles/favicon.ico"));
}

TEST_F(FileCacheTest, file_cache_should_compress_file)
{
  namespace fs = std::filesystem;

  // Cleanup
  fs::path zipped(m_gzipDir);
  zipped /= "zipped_file.txt.gz";
  if (fs::exists(zipped))
  {
    fs::remove(zipped);
  }

  m_cache->addDirectory("/resources", m_gzipDir.string(), "none.txt");
  m_cache->setMinCompressedFileSize(1024);
  auto file = m_cache->getFile("/resources/zipped_file.txt");

  ASSERT_TRUE(file);
  EXPECT_EQ("text/plain", file->m_mimeType);
  EXPECT_TRUE(file->m_cached);
  EXPECT_FALSE(file->m_pathGz);

  auto gzFile = waitForGzip(*m_cache);

  ASSERT_TRUE(gzFile);
  EXPECT_EQ("text/plain", gzFile->m_mimeType);
  EXPECT_TRUE(gzFile->m_cached);
  EXPECT_TRUE(gzFile->m_pathGz);

  // Cleanup
  if (fs::exists(zipped))
  {
    fs::remove(zipped);
  }
}

TEST_F(FileCacheTest, file_cache_should_compress_file_from_io_context)
{
  namespace fs = std::filesystem;

  // Cleanup
  fs::path zipped(m_gzipDir);
  zipped /= "zipped_file.txt.gz";
  if (fs::exists(zipped))
  {
    fs::remove(zipped);
  }

  m_cache->addDirectory("/resources", m_gzipDir.string(), "none.txt");
  m_cache->setMinCompressedFileSize(1024);

  boost::asio::io_context context;

  bool ran {false};
  CachedFilePtr gzFile;
  boost::asio::post(context, [&context, &ran, &gzFile, this]() {
    gzFile = m_cache->getFile("/resources/zipped_file.txt", "gzip, deflate"s, &context);

    ASSERT_TRUE(gzFile);
    EXPECT_EQ("text/plain", gzFile->m_mimeType);
    EXPECT_TRUE(gzFile->m_cached);
    EXPECT_TRUE(gzFile->m_pathGz);

    ran = true;
    context.stop();
  });

  context.run();
  EXPECT_TRUE(ran);
  EXPECT_TRUE(gzFile);
  EXPECT_TRUE(gzFile->m_pathGz);
  EXPECT_TRUE(fs::exists(*gzFile->m_pathGz));
  EXPECT_EQ(zipped, *gzFile->m_pathGz);

  // Cleanup
  if (fs::exists(zipped))
  {
    fs::remove(zipped);
  }
}

// The request waits for the compression on a worker of the agent's context. When the context has
// nothing else to do, the request must still return as soon as the file is compressed.
TEST_F(FileCacheTest, compression_should_not_wait_for_an_idle_io_context)
{
  m_cache->addDirectory("/resources", m_gzipDir.string(), "none.txt");
  m_cache->setMinCompressedFileSize(1024);

  boost::asio::io_context context;
  CachedFilePtr gzFile;
  std::chrono::steady_clock::duration elapsed {};
  boost::asio::post(context, [&]() {
    const auto start = std::chrono::steady_clock::now();
    gzFile = m_cache->getFile("/resources/zipped_file.txt", "gzip, deflate"s, &context);
    elapsed = std::chrono::steady_clock::now() - start;
  });
  context.run();

  ASSERT_TRUE(gzFile);
  EXPECT_TRUE(gzFile->m_pathGz);
  EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 500);
}

TEST_F(FileCacheTest, concurrent_requests_share_one_gzip_generation)
{
  namespace fs = std::filesystem;

  const fs::path zipped = m_gzipDir / "zipped_file.txt.gz";
  fs::remove(zipped);

  m_cache->addDirectory("/resources", m_gzipDir.string(), "none.txt");
  m_cache->setMinCompressedFileSize(1024);

  std::barrier ready {3};
  auto request = [this, &ready] {
    ready.arrive_and_wait();
    return m_cache->getFile("/resources/zipped_file.txt", "gzip, deflate"s);
  };

  auto first = std::async(std::launch::async, request);
  auto second = std::async(std::launch::async, request);
  ready.arrive_and_wait();

  ASSERT_TRUE(first.get());
  ASSERT_TRUE(second.get());
  const auto compressedFile = waitForGzip(*m_cache);
  ASSERT_TRUE(compressedFile->m_pathGz);
  EXPECT_TRUE(fs::exists(*compressedFile->m_pathGz));

  fs::remove(zipped);
}

TEST_F(FileCacheTest, destroys_compression_pool_without_leaving_temporary_file)
{
  namespace fs = std::filesystem;

  const fs::path zipped = m_gzipDir / "zipped_file.txt.gz";
  const fs::path temporary = m_gzipDir / "zipped_file.txt.gz.tmp";
  fs::remove(zipped);
  fs::remove(temporary);

  {
    FileCache cache;
    cache.addDirectory("/resources", m_gzipDir.string(), "none.txt");
    cache.setMinCompressedFileSize(1024);
    ASSERT_TRUE(cache.getFile("/resources/zipped_file.txt", "gzip, deflate"s));
  }

  EXPECT_FALSE(fs::exists(temporary));
  fs::remove(zipped);
}

static inline void touch(const std::filesystem::path& file)
{
  namespace fs = std::filesystem;
  namespace ch = std::chrono;

  auto now = fs::file_time_type::clock::now();
  fs::last_write_time(file, now);
}

TEST_F(FileCacheTest, file_cache_should_recompress_if_gzip_older_than_file)
{
  namespace fs = std::filesystem;
  namespace ch = std::chrono;

  // Cleanup
  fs::path zipped(m_gzipDir);
  zipped /= "zipped_file.txt.gz";
  if (fs::exists(zipped))
  {
    fs::remove(zipped);
  }

  m_cache->addDirectory("/resources", m_gzipDir.string(), "none.txt");
  m_cache->setMinCompressedFileSize(1024);
  auto gzFile = waitForGzip(*m_cache);

  ASSERT_TRUE(gzFile);
  EXPECT_EQ("text/plain", gzFile->m_mimeType);
  EXPECT_TRUE(gzFile->m_cached);
  EXPECT_TRUE(gzFile->m_pathGz);

  ASSERT_TRUE(fs::exists(*gzFile->m_pathGz));

  auto zipTime = fs::last_write_time(*gzFile->m_pathGz);
  auto fileTime = fs::last_write_time(gzFile->m_path);
  ASSERT_GT(zipTime, fileTime);

  std::this_thread::sleep_for(1s);
  touch(gzFile->m_path);
  std::this_thread::sleep_for(1s);
  auto gzFile2 = waitForGzip(*m_cache);
  ASSERT_TRUE(gzFile2);

  auto zipTime2 = fs::last_write_time(*gzFile2->m_pathGz);
  ASSERT_GT(zipTime2, zipTime);

  auto fileTime2 = fs::last_write_time(gzFile2->m_path);
  ASSERT_GT(zipTime2, fileTime2);

  m_cache->clear();

  std::this_thread::sleep_for(1s);
  touch(gzFile->m_path);
  std::this_thread::sleep_for(1s);
  auto gzFile3 = waitForGzip(*m_cache);
  ASSERT_TRUE(gzFile3);

  auto zipTime3 = fs::last_write_time(*gzFile3->m_pathGz);
  ASSERT_GT(zipTime3, zipTime2);

  auto fileTime3 = fs::last_write_time(gzFile3->m_path);
  ASSERT_GT(zipTime3, fileTime3);

  // Cleanup
  if (fs::exists(zipped))
  {
    fs::remove(zipped);
  }
}

TEST_F(FileCacheTest, should_find_mtconnect_schema_files_for_xsd_and_json)
{
  auto files = m_cache->registerDirectory("/myschemas", PROJECT_ROOT_DIR "/schemas", "2.7");
  ASSERT_EQ(8, files.size());

  auto exists = [&files](const std::string& uri) -> std::optional<MTConnectSchema> {
    auto it = std::find_if(files.begin(), files.end(),
                           [&uri](const MTConnectSchema& s) { return s.m_uri == uri; });
    if (it != files.end())
    {
      return *it;
    }
    else
    {
      return std::nullopt;
    }
  };

  auto devicesXsd = exists("/myschemas/MTConnectDevices_2.7.xsd");
  ASSERT_TRUE(devicesXsd);
  EXPECT_EQ(SchemaType::XSD, devicesXsd->m_type);
  EXPECT_EQ("Devices", devicesXsd->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectDevices_2.7.xsd"));

  auto devicesJson = exists("/myschemas/MTConnectDevices_2.7.schema.json");
  ASSERT_TRUE(devicesJson);
  EXPECT_EQ(SchemaType::JSON, devicesJson->m_type);
  EXPECT_EQ("Devices", devicesJson->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectDevices_2.7.schema.json"));

  auto streamsXsd = exists("/myschemas/MTConnectStreams_2.7.xsd");
  ASSERT_TRUE(streamsXsd);
  EXPECT_EQ(SchemaType::XSD, streamsXsd->m_type);
  EXPECT_EQ("Streams", streamsXsd->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectStreams_2.7.xsd"));

  auto streamsJson = exists("/myschemas/MTConnectStreams_2.7.schema.json");
  ASSERT_TRUE(streamsJson);
  EXPECT_EQ(SchemaType::JSON, streamsJson->m_type);
  EXPECT_EQ("Streams", streamsJson->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectStreams_2.7.schema.json"));

  auto assetsXsd = exists("/myschemas/MTConnectAssets_2.7.xsd");
  ASSERT_TRUE(assetsXsd);
  EXPECT_EQ(SchemaType::XSD, assetsXsd->m_type);
  EXPECT_EQ("Assets", assetsXsd->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectAssets_2.7.xsd"));

  auto assetsJson = exists("/myschemas/MTConnectAssets_2.7.schema.json");
  ASSERT_TRUE(assetsJson);
  EXPECT_EQ(SchemaType::JSON, assetsJson->m_type);
  EXPECT_EQ("Assets", assetsJson->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectAssets_2.7.schema.json"));

  auto errorsXsd = exists("/myschemas/MTConnectError_2.7.xsd");
  ASSERT_TRUE(errorsXsd);
  EXPECT_EQ(SchemaType::XSD, errorsXsd->m_type);
  EXPECT_EQ("Error", errorsXsd->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectError_2.7.xsd"));

  auto errorsJson = exists("/myschemas/MTConnectError_2.7.schema.json");
  ASSERT_TRUE(errorsJson);
  EXPECT_EQ(SchemaType::JSON, errorsJson->m_type);
  EXPECT_EQ("Error", errorsJson->m_doc);
  EXPECT_TRUE(m_cache->hasFile("/myschemas/MTConnectError_2.7.schema.json"));
}
