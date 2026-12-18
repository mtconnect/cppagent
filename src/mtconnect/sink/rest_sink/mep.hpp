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

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mtconnect::sink::rest_sink {
  /// Request parameters and the inclusive bounds resolved at the start of capture.
  struct MepCapture
  {
    bool m_sample {false};
    bool m_includeAssets {false};
    uint64_t m_instanceId {0};
    std::string m_startedAt;
    std::string m_sender;
    std::string m_schemaVersion;
    std::optional<std::string> m_device;
    std::optional<std::string> m_path;
    std::optional<uint64_t> m_at;
    std::optional<uint64_t> m_from;
    std::optional<uint64_t> m_to;
    uint64_t m_first {0};
    uint64_t m_last {0};
  };

  /// Writes one MTConnect Exchange Package, compressing XML as each document arrives.
  class MepWriter
  {
  public:
    MepWriter(const MepCapture& capture, std::string_view probe);
    ~MepWriter();

    void addStream(std::string_view xml, uint64_t first, uint64_t last, uint64_t count);
    void addAssets(std::string_view xml, size_t count);

    /// For an interrupted capture, next is the first sequence still to examine.
    std::string finish(std::string_view reason = {}, std::optional<uint64_t> next = {},
                       std::string_view assetError = {});

  private:
    struct Archive;
    std::unique_ptr<Archive> m_archive;
  };
}  // namespace mtconnect::sink::rest_sink
