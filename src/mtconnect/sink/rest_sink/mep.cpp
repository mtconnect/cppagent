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

#include "mep.hpp"

#include <boost/algorithm/hex.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <format>
#include <iterator>
#include <map>
#include <openssl/sha.h>
#include <stdexcept>
#include <vector>

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

#include "mtconnect/config.hpp"
#include "mtconnect/printer/json_printer_helper.hpp"
#include "mtconnect/utilities.hpp"

namespace mtconnect::sink::rest_sink {
  using namespace std;

  namespace {
    using Writer = rapidjson::Writer<rapidjson::StringBuffer>;
    using Object = printer::AutoJsonObject<Writer>;
    using Array = printer::AutoJsonArray<Writer>;

    string uuid() { return boost::uuids::to_string(boost::uuids::random_generator {}()); }

    string sha256(string_view bytes)
    {
      unsigned char digest[SHA256_DIGEST_LENGTH];
      if (!SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest))
        throw runtime_error("Cannot compute MEP SHA-256 hash");

      string result;
      result.reserve(sizeof(digest) * 2);
      boost::algorithm::hex_lower(begin(digest), end(digest), back_inserter(result));
      return result;
    }

    void range(Writer& writer, const char* key, uint64_t first, uint64_t last)
    {
      // MEP 1.0 readers represent both inclusive bounds as signed 64-bit integers.
      if (first > INT64_MAX || last > INT64_MAX)
        throw out_of_range("MEP sequence exceeds the signed 64-bit range");
      Object bounds(writer, key);
      bounds.AddPairs("from", first, "to", last);
    }

    // Write directly into the HTTP response body. No exceptions may cross miniz's C callbacks.
    size_t writeBytes(void* opaque, mz_uint64 offset, const void* data, size_t size) noexcept
    {
      auto& body = *static_cast<string*>(opaque);
      if (offset > body.size())
        return 0;
      try
      {
        body.replace(size_t(offset), size, static_cast<const char*>(data), size);
        return size;
      }
      catch (...)
      {
        return 0;
      }
    }
  }  // namespace

  struct MepWriter::Archive
  {
    struct Stream
    {
      string m_path;
      uint64_t m_first;
      uint64_t m_last;
    };

    explicit Archive(const MepCapture& capture) : m_capture(capture)
    {
      m_zip.m_pWrite = writeBytes;
      m_zip.m_pIO_opaque = &m_body;
      if (!mz_zip_writer_init(&m_zip, 0))
        throw runtime_error("Cannot initialize MEP archive");
    }

    ~Archive() { mz_zip_writer_end(&m_zip); }

    void add(const string& path, string_view bytes)
    {
      if (path != "integrity.json" && !m_hashes.emplace(path, sha256(bytes)).second)
        throw runtime_error("Duplicate MEP archive path");
      if (!mz_zip_writer_add_mem(&m_zip, path.c_str(), bytes.data(), bytes.size(), MZ_BEST_SPEED))
        throw runtime_error("Cannot write MEP archive entry");
    }

    void addJson(const char* path, auto render)
    {
      rapidjson::StringBuffer buffer;
      Writer writer(buffer);
      {
        Object root(writer);
        render(writer, root);
      }
      add(path, string_view(buffer.GetString(), buffer.GetSize()));
    }

    void manifest(Writer& writer, Object& root, bool complete) const
    {
      auto instance = to_string(m_capture.m_instanceId);
      root.AddPairs("packageId", uuid(), "packageType", "TIP", "profile",
                    "MTConnect-Exchange-Package", "profileVersion", "1.0", "createdAt",
                    m_capture.m_startedAt, "createdBy", GetAgentVersion());
      {
        Object source(writer, "source");
        source.AddPairs("protocol", "MTConnect");
        Object attr(writer, "attributes");
        auto version = std::format("{}.{}.{}.{}", AGENT_VERSION_MAJOR, AGENT_VERSION_MINOR,
                                   AGENT_VERSION_PATCH, AGENT_VERSION_BUILD);
        attr.AddPairs("sender", m_capture.m_sender, "agentVersion", version, "instanceId", instance,
                      "schemaVersion", m_capture.m_schemaVersion);
      }
      {
        Array contexts(writer, "contexts");
        Object context(writer);
        context.AddPairs("contextId", m_contextId, "path", m_path, "instanceId", instance,
                         "mtConnectVersion", m_capture.m_schemaVersion);
        {
          Object model(writer, "deviceModel");
          const auto& hash = m_hashes.at(m_devices);
          model.AddPairs("path", m_devices, "hash", hash, "fingerprint", hash);
        }
        {
          Object streams(writer, "streams");
          streams.AddPairs("path", m_path + "/streams", "isComplete", complete);
          range(writer, "sequenceRange", m_first, m_last);
          Array documents(writer, "documents");
          for (const auto& stream : m_streams)
          {
            // The reader recomputes collection completeness from all document flags.
            Object doc(writer);
            doc.AddPairs("path", stream.m_path, "hash", m_hashes.at(stream.m_path), "isComplete",
                         complete);
            range(writer, "sequenceRange", stream.m_first, stream.m_last);
          }
        }
        if (m_assetCount)
        {
          Object assets(writer, "assets");
          assets.AddPairs("path", m_path + "/assets", "count", 1);
          Array documents(writer, "documents");
          Object doc(writer);
          doc.AddPairs("path", m_assets, "hash", m_hashes.at(m_assets), "documentType", "snapshot",
                       "assetCount", *m_assetCount);
        }
      }
      Array artifacts(writer, "artifacts");
      auto artifact = [&](const string& path, const char* type) {
        Object item(writer);
        item.AddPairs("path", path, "type", type);
      };
      artifact(m_devices, "device-model");
      for (const auto& stream : m_streams)
        artifact(stream.m_path, "stream-document");
      if (m_assetCount)
        artifact(m_assets, "asset-document");
    }

    void provenance(Writer& writer, string_view reason, optional<uint64_t> next,
                    string_view assetError) const
    {
      auto finishedAt = getCurrentTime(GMT_UV_SEC);
      {
        Array agents(writer, "agents");
        Object agent(writer);
        agent.AddPairs("agentId", "source-agent", "type", "MTConnectAgent", "name",
                       m_capture.m_sender);
        Object attributes(writer, "attributes");
        attributes.AddPairs("instanceId", to_string(m_capture.m_instanceId));
      }

      auto assetDetails = [&](Object& obj) {
        obj.AddPairs("status", !m_capture.m_includeAssets ? "not-requested"
                               : m_assetCount             ? "collected"
                                                          : "unavailable");
        if (m_assetCount)
          obj.AddPairs("returnedCount", *m_assetCount, "artifactPath", m_assets, "removed", true,
                       "retrievedAt", m_retrievedAt);
        if (!assetError.empty())
        {
          Array warnings(writer, "warnings");
          warnings.Add(assetError);
        }
      };
      {
        Array events(writer, "events");
        {
          Object event(writer);
          event.AddPairs("eventId", uuid(), "type", "packaging", "timestamp", finishedAt,
                         "performedBy", "source-agent");
          Object details(writer, "details");
          const bool partial = !reason.empty() || !assetError.empty();
          details.AddPairs("mode", m_capture.m_sample ? "sample" : "current", "status",
                           partial ? "partial" : "complete", "startedAt", m_capture.m_startedAt,
                           "finishedAt", finishedAt, "observationCount", to_string(m_observations));
          {
            Object request(writer, "request");
            request.AddPairs("includeAssets", m_capture.m_includeAssets);
            if (m_capture.m_device)
              request.AddPairs("device", *m_capture.m_device);
            if (m_capture.m_path)
              request.AddPairs("path", *m_capture.m_path);
            if (m_capture.m_at)
              request.AddPairs("at", *m_capture.m_at);
            if (m_capture.m_from)
              request.AddPairs("from", *m_capture.m_from);
            if (m_capture.m_to)
              request.AddPairs("to", *m_capture.m_to);
          }
          range(writer, "intendedRange", m_capture.m_first, m_capture.m_last);
          if (m_streams.empty())
          {
            writer.Key("capturedRange");
            writer.Null();
          }
          else
            range(writer, "capturedRange", m_first, m_last);
          if (next && *next <= m_capture.m_last)
            range(writer, "uncapturedRange", *next, m_capture.m_last);
          else
          {
            writer.Key("uncapturedRange");
            writer.Null();
          }
          writer.Key("reason");
          if (partial)
          {
            Object failure(writer);
            failure.AddPairs("code", reason.empty() ? "asset-unavailable" : "capture-incomplete",
                             "message", reason.empty() ? assetError : reason);
          }
          else
            writer.Null();
          Object assets(writer, "assets");
          assetDetails(assets);
        }
        if (m_capture.m_includeAssets)
        {
          Object event(writer);
          event.AddPairs("eventId", uuid(), "type", "asset-acquisition", "timestamp", finishedAt,
                         "performedBy", "source-agent");
          Object details(writer, "details");
          assetDetails(details);
        }
      }
      Array assertions(writer, "assertions");
    }

    void integrity(Writer& writer, Object& root) const
    {
      root.AddPairs("hashAlgorithm", "SHA-256");
      string material;
      {
        Array files(writer, "files");
        // MEP hashes the ordinal path order, separated by LF with no trailing newline.
        for (const auto& [path, hash] : m_hashes)
        {
          Object entry(writer);
          entry.AddPairs("path", path, "hash", hash);
          if (!material.empty())
            material += '\n';
          material += path + ":" + hash;
        }
      }
      {
        Object package(writer, "packageHash");
        package.AddPairs("algorithm", "SHA-256", "value", sha256(material));
      }
      Array signatures(writer, "signatures");
    }

    const MepCapture m_capture;
    const string m_contextId {uuid()};
    const string m_path {"payload/mtconnect/contexts/" + m_contextId};
    const string m_devices {m_path + "/devices.xml"};
    const string m_assets {m_path + "/assets/snapshots/retained.xml"};
    vector<Stream> m_streams;
    uint64_t m_first {0};
    uint64_t m_last {0};
    uint64_t m_observations {0};
    optional<uint64_t> m_assetCount;
    string m_retrievedAt;
    map<string, string> m_hashes;
    string m_body;
    mz_zip_archive m_zip {};
  };

  MepWriter::MepWriter(const MepCapture& capture, string_view probe)
    : m_archive(make_unique<Archive>(capture))
  {
    m_archive->add(m_archive->m_devices, probe);
  }

  MepWriter::~MepWriter() = default;

  void MepWriter::addStream(string_view xml, uint64_t first, uint64_t last, uint64_t count)
  {
    auto& archive = *m_archive;
    auto path = std::format("{}/streams/{}-{}.xml", archive.m_path, first, last);
    archive.add(path, xml);
    if (archive.m_streams.empty() || first < archive.m_first)
      archive.m_first = first;
    if (last > archive.m_last)
      archive.m_last = last;
    archive.m_observations += count;
    archive.m_streams.push_back({std::move(path), first, last});
  }

  void MepWriter::addAssets(string_view xml, size_t count)
  {
    auto& archive = *m_archive;
    archive.m_retrievedAt = getCurrentTime(GMT_UV_SEC);
    archive.add(archive.m_assets, xml);
    archive.m_assetCount = count;
  }

  string MepWriter::finish(string_view reason, optional<uint64_t> next, string_view assetError)
  {
    auto& archive = *m_archive;
    archive.addJson("manifest.json", [&](Writer& writer, Object& root) {
      archive.manifest(writer, root, reason.empty() && !archive.m_streams.empty());
    });
    archive.addJson("provenance.json", [&](Writer& writer, Object&) {
      archive.provenance(writer, reason, next, assetError);
    });
    archive.addJson("integrity.json",
                    [&](Writer& writer, Object& root) { archive.integrity(writer, root); });
    if (!mz_zip_writer_finalize_archive(&archive.m_zip))
      throw runtime_error("Cannot finalize MEP archive");
    return std::move(archive.m_body);
  }
}  // namespace mtconnect::sink::rest_sink
