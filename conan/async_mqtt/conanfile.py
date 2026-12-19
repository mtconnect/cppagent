from conan import ConanFile
from conan.tools.files import copy, get
import os


class AsyncMqttConan(ConanFile):
    name = "async_mqtt"
    version = "10.3.1"
    license = "BSL-1.0"
    author = "Takatoshi Kondo redboltz@gmail.com"
    url = "https://github.com/redboltz/async_mqtt"
    description = "MQTT client/server/broker for C++17 based on Boost.Asio"
    topics = ("mqtt",)
    # async_mqtt is header-only; the embeddable broker lives under tool/include
    # and uses OpenSSL (security.hpp -> <openssl/evp.h>) plus Boost.Asio/Beast.
    requires = ["boost/1.88.0", "openssl/3.6.0"]
    no_copy_source = True

    def source(self):
        get(self,
            "https://github.com/redboltz/async_mqtt/archive/refs/tags/%s.zip" % self.version,
            strip_root=True, destination=self.source_folder)

    def package(self):
        # Public library headers: include/async_mqtt/...
        copy(self, "*", os.path.join(self.source_folder, "include"),
             os.path.join(self.package_folder, "include"))
        # Embeddable broker headers: tool/include/broker, tool/include/coro_broker.
        # Merged into the same include root so broker.hpp's <broker/...> and
        # <async_mqtt/all.hpp> both resolve from one -I path.
        copy(self, "*", os.path.join(self.source_folder, "tool", "include"),
             os.path.join(self.package_folder, "include"))

    def package_info(self):
        self.cpp_info.bindirs = []
        self.cpp_info.libdirs = []

    def package_id(self):
        # Header-only: one package regardless of settings.
        self.info.clear()
