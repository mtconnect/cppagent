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

#include "file_cache.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/asio.hpp>
#include <boost/iostreams/copy.hpp>
#include <boost/iostreams/device/file.hpp>
#include <boost/iostreams/filter/gzip.hpp>
#include <boost/iostreams/filter/zlib.hpp>
#include <boost/iostreams/filtering_stream.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <regex>

#include "cached_file.hpp"
#include "mtconnect/logging.hpp"

using namespace std;

namespace mtconnect::sink::rest_sink {
  FileCache::FileCache(size_t max)
    : m_mimeTypes({{{".xsl", "text/xsl"},
                    {".xml", "text/xml"},
                    {".json", "application/json"},
                    {".js", "text/javascript"},
                    {".obj", "model/obj"},
                    {".stl", "model/stl"},
                    {".css", "text/css"},
                    {".xsd", "text/xml"},
                    {".jpg", "image/jpeg"},
                    {".jpeg", "image/jpeg"},
                    {".png", "image/png"},
                    {".txt", "text/plain"},
                    {".html", "text/html"},
                    {".ico", "image/x-icon"}}}),
      m_maxCachedFileSize(max)
  {
    NAMED_SCOPE("file_cache");
  }

  FileCache::~FileCache()
  {
    m_compressionPool.stop();
    m_compressionPool.join();
  }

  namespace fs = std::filesystem;

  // Register a file
  MTConnectSchemaList FileCache::registerDirectory(const string& uri, const fs::path& pathName,
                                                   const string& version)
  {
    MTConnectSchemaList namespaces;

    try
    {
      fs::path path(pathName);

      if (!fs::exists(path))
      {
        LOG(warning) << "The following path " << pathName
                     << " cannot be found, full path: " << path;
      }
      else if (!fs::is_directory(path))
      {
        auto ns = registerFile(uri, path, version);
        if (ns)
          namespaces.emplace_back(*ns);
      }
      else
      {
        fs::path baseUri(uri, fs::path::format::generic_format);

        for (auto& file : fs::directory_iterator(path))
        {
          string name = (file.path().filename()).string();
          fs::path uri = baseUri / name;

          auto ns = registerFile(uri.generic_string(), (file.path()).string(), version);
          if (ns)
            namespaces.emplace_back(*ns);
        }
      }
    }
    catch (const fs::filesystem_error& e)
    {
      LOG(warning) << "The following path " << pathName << " cannot be accessed: " << e.what();
    }

    return namespaces;
  }

  std::optional<MTConnectSchema> FileCache::registerFile(const std::string& uri,
                                                         const fs::path& path,
                                                         const std::string& version)
  {
    optional<MTConnectSchema> ns;

    if (!fs::exists(path))
    {
      LOG(warning) << "The following path " << path
                   << " cannot be found, full path: " << fs::absolute(path);
      return nullopt;
    }
    else if (!fs::is_regular_file(path))
    {
      LOG(warning) << "The following path " << path
                   << " is not a regular file: " << fs::absolute(path);
      return nullopt;
    }

    // Make sure the uri is using /
    string gen;
    gen.resize(uri.size());
    replace_copy(uri.begin(), uri.end(), gen.begin(), '\\', '/');

    m_fileMap.emplace(gen, fs::absolute(path));
    string name = path.filename().string();

    // Check if the file name maps to a standard MTConnect schema file.
    // Matches: MTConnect{Type}_{version}.xsd  or  MTConnect{Type}_{version}.schema.json
    static const regex s_mtcSchema(
        R"(^MTConnect(Error|Devices|Assets|Streams)_(\d\.\d+)(\.xsd|.schema\.json)$)");

    smatch match;
    if (regex_match(name, match, s_mtcSchema) && match[2].str() == version)
    {
      if (match[3].str() == ".xsd")
        ns = make_optional<MTConnectSchema>(SchemaType::XSD, uri, match[1].str());
      else if (match[3].str() == ".schema.json")
        ns = make_optional<MTConnectSchema>(SchemaType::JSON, uri, match[1].str());
      else
        LOG(warning) << "Unrecognized schema file extension: " << match[3].str();
    }

    return ns;
  }

  CachedFilePtr FileCache::redirect(const std::string& name, const Directory& dir)
  {
    static const char* body = R"(<html>
<head><title>301 Moved Permanently</title></head>
<body>
<center><h1>301 Moved Permanently</h1></center>
<hr><center>MTConnect Agent</center>
</body>
</html>
)";

    auto file = make_shared<CachedFile>(body, strlen(body), "text/html"s);
    file->m_redirect = dir.first + "/" + dir.second.second;
    m_fileCache.insert_or_assign(name, file);
    return file;
  }

  std::shared_future<bool> FileCache::compressFile(const CachedFilePtr& file)
  {
    NAMED_SCOPE("FileCache::compressFile")

    namespace fs = std::filesystem;
    namespace io = boost::iostreams;

    std::lock_guard<std::recursive_mutex> lock(m_cacheLock);

    const fs::path zipped(file->m_path.string() + ".gz");
    if (fs::exists(zipped) && fs::last_write_time(file->m_path) <= fs::last_write_time(zipped))
    {
      file->m_pathGz = zipped;
      return {};
    }

    if (const auto existing = m_compressions.find(file->m_path); existing != m_compressions.end())
      return existing->second;

    const fs::path temporary(file->m_path.string() + ".gz.tmp");
    const auto sourceTime = fs::last_write_time(file->m_path);
    auto promise = make_shared<std::promise<bool>>();
    auto future = promise->get_future().share();
    m_compressions.emplace(file->m_path, future);

    boost::asio::post(m_compressionPool, [this, file, zipped, temporary, sourceTime, promise] {
      bool generated = false;
      try
      {
        fs::remove(temporary);
        LOG(debug) << "gzipping " << file->m_path << " to " << zipped;

        ifstream input(file->m_path, ios_base::in | ios_base::binary);
        if (!input)
          throw std::runtime_error("Cannot open source file");

        io::filtering_ostream output;
        output.push(io::gzip_compressor(io::gzip_params(io::gzip::best_compression)));
        output.push(io::file_sink(temporary.string(), ios_base::out | ios_base::binary));
        io::copy(input, output);
        output.reset();
        generated = true;
      }
      catch (const std::exception& e)
      {
        LOG(error) << "Error compressing " << file->m_path << ": " << e.what();
      }

      try
      {
        std::lock_guard<std::recursive_mutex> lock(m_cacheLock);
        m_compressions.erase(file->m_path);
        bool published = false;
        if (generated && fs::last_write_time(file->m_path) == sourceTime)
        {
          fs::remove(zipped);
          fs::rename(temporary, zipped);
          published = true;
          LOG(debug) << "done";
        }
        else
        {
          std::error_code error;
          fs::remove(temporary, error);
        }
        promise->set_value(published);
      }
      catch (const std::exception& e)
      {
        std::lock_guard<std::recursive_mutex> lock(m_cacheLock);
        m_compressions.erase(file->m_path);
        std::error_code error;
        fs::remove(temporary, error);
        LOG(error) << "Error publishing compressed file " << file->m_path << ": " << e.what();
        promise->set_value(false);
      }
    });
    return future;
  }

  CachedFilePtr FileCache::findFileInDirectories(const std::string& name)
  {
    namespace fs = std::filesystem;

    for (const auto& dir : m_directories)
    {
      if (name.starts_with(dir.first))
      {
        auto fileName = boost::erase_first_copy(name, dir.first);
        if (fileName.empty())
        {
          return redirect(name, dir);
        }

        if (fileName[0] == '/')
          fileName.erase(0, 1);

        if (fileName.empty())
        {
          fileName = dir.second.second;
        }

        fs::path requested {fileName};
        if (requested.is_absolute())
        {
          LOG(warning) << "Rejecting absolute path in static file request: " << name;
          continue;
        }

        std::error_code error;
        auto root = fs::weakly_canonical(dir.second.first, error);
        if (error)
        {
          LOG(warning) << "Cannot resolve static file root " << dir.second.first << ": "
                       << error.message();
          continue;
        }

        auto path = fs::weakly_canonical(root / requested, error);
        if (error)
        {
          LOG(warning) << "Cannot resolve static file request " << name << ": " << error.message();
          continue;
        }

        auto relative = path.lexically_relative(root);
        if (relative.empty() || relative.is_absolute() ||
            std::any_of(relative.begin(), relative.end(),
                        [](const auto& component) { return component == ".."; }))
        {
          LOG(warning) << "Rejecting static file request outside configured directory: " << name;
          continue;
        }

        if (fs::exists(path))
        {
          size_t size = (size_t)fs::file_size(path);
          auto ext = path.extension().string();

          auto file =
              make_shared<CachedFile>(path, getMimeType(ext), size <= m_maxCachedFileSize, size);

          m_fileCache.insert_or_assign(name, file);
          return file;
        }
      }
    }

    LOG(warning) << "Cannot find file: " << name;

    return nullptr;
  }

  CachedFilePtr FileCache::getFile(const std::string& name,
                                   const std::optional<std::string> acceptEncoding,
                                   boost::asio::io_context* context)
  {
    namespace fs = std::filesystem;

    try
    {
      CachedFilePtr file;

      {
        std::lock_guard<std::recursive_mutex> lock(m_cacheLock);

        auto cached = m_fileCache.find(name);
        if (cached != m_fileCache.end())
        {
          auto fp = cached->second;
          if (!fp->m_cached || fp->m_redirect)
          {
            file = fp;
          }
          else
          {
            // Cleanup files if they have changed since last cached
            // Also remove any gzipped content as well
            auto lastWrite = std::filesystem::last_write_time(fp->m_path);
            if (lastWrite == fp->m_lastWrite)
              file = fp;
            else
            {
              if (fp->m_pathGz && fs::exists(*fp->m_pathGz))
                fs::remove(*fp->m_pathGz);
              fp->m_pathGz.reset();
            }
          }
        }

        if (!file)
        {
          auto path = m_fileMap.find(name);
          if (path != m_fileMap.end())
          {
            auto ext = path->second.extension().string();
            auto size = fs::file_size(path->second);
            file = make_shared<CachedFile>(path->second, getMimeType(ext),
                                           size <= m_maxCachedFileSize, size);
            m_fileCache.insert_or_assign(name, file);
          }
          else
          {
            file = findFileInDirectories(name);
          }
        }
      }

      if (file)
      {
        if (acceptEncoding && acceptEncoding->find("gzip") != string::npos &&
            file->m_size >= m_minCompressedFileSize)
        {
          auto future = compressFile(file);
          if (future.valid())
          {
            if (context)
            {
              using namespace std::chrono_literals;
              // Keep the context's other work going. Only block on the compression, since its
              // completion does not wake a thread that is waiting in the context.
              while (future.wait_for(0ms) == std::future_status::timeout)
              {
                if (context->poll_one() == 0)
                  future.wait_for(1ms);
              }
            }
            else
            {
              future.wait();
            }

            if (future.get())
            {
              std::lock_guard<std::recursive_mutex> lock(m_cacheLock);
              file->m_pathGz = file->m_path.string() + ".gz";
            }
          }
        }
      }
      else
      {
        LOG(warning) << "Cannot find file: " << name;
      }

      return file;
    }
    catch (const fs::filesystem_error& e)
    {
      LOG(warning) << "Cannot open file " << name << ": " << e.what();
    }

    return nullptr;
  }

  void FileCache::addDirectory(const std::string& uri, const std::string& pathName,
                               const std::string& index)
  {
    fs::path path(pathName);
    if (fs::exists(path))
    {
      string root(uri);
      if (root.ends_with("/"))
      {
        boost::erase_last(root, "/");
      }
      m_directories.emplace(root, make_pair(fs::canonical(path), index));
    }
    else
    {
      LOG(warning) << "Cannot find path " << pathName << " for " << uri;
    }
  }
}  // namespace mtconnect::sink::rest_sink
