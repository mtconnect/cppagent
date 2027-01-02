from conan import ConanFile
from conan.tools.files import copy, get, replace_in_file
import os


class AsyncMqttConan(ConanFile):
    name = "async_mqtt"
    # Merge of pull request 465 on main, after 10.3.1. It has the fixes for issues 462
    # and 464 that 10.3.1 lacks. Use the 10.3.2 tag once it is released.
    version = "10.3.2-pre.20270102"
    commit = "110634675198e3ae6bd65e22d2f157f0eb468b99"
    license = "BSL-1.0"
    author = "Takatoshi Kondo redboltz@gmail.com"
    url = "https://github.com/redboltz/async_mqtt"
    description = "MQTT client/server/broker for C++17 based on Boost.Asio"
    topics = ("mqtt",)
    # async_mqtt is header-only; the embeddable broker lives under tool/include
    # and uses OpenSSL (security.hpp -> <openssl/evp.h>) plus Boost.Asio/Beast.
    requires = ["boost/1.91.0", "openssl/3.6.0"]
    no_copy_source = True

    def source(self):
        get(self,
            "https://github.com/redboltz/async_mqtt/archive/%s.zip" % self.commit,
            strip_root=True, destination=self.source_folder)
        self._fix_broker_shutdown()

    def _fix_broker_shutdown(self):
        # Destroying the broker destroys its sessions, and a connected session then
        # publishes its last will. A retained will locks mtx_retains_, which upstream
        # declares after sessions_ and so has already destroyed, and the process aborts.
        # Declare the retained messages first. Remove this once upstream has the fix; the
        # build fails here if upstream changes these lines.
        broker = os.path.join(self.source_folder, "tool", "include", "broker", "broker.hpp")
        retains = (
            "    mutable mutex mtx_retains_;\n"
            "    retained_messages retains_; ///< A list of messages retained so they can"
            " be sent to newly subscribed clients.\n"
            "\n")
        sessions = "    ///< Map of active client id and connections\n"
        replace_in_file(self, broker, retains, "")
        replace_in_file(self, broker, sessions, retains + sessions)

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
