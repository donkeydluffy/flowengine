// Plugin code signatures (D14, FR-SEC-005): by default nothing is checked; a required
// signature refuses unsigned, ad-hoc, tampered and wrongly signed libraries before they are
// opened; the allowlist and a requirement both apply when both are configured; platforms
// without a code signing API refuse a required signature as Unimplemented. A Developer ID
// signature needs a certificate the build machine does not have: the accepted case is shown
// on an Apple-signed system program instead.
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/node_registry.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "platform/codesign.h"

namespace {

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

fe::Result<fe::PluginInfo> load(const std::string& path, fe::PluginLoaderOptions options) {
  fe::NodeRegistry registry;
  fe::PluginLoader loader(registry, std::move(options));
  fe::Result<fe::PluginInfo> loaded = loader.load(path);
  if (!loaded.ok()) {
    // Refused before anything was registered.
    CHECK(registry.type_ids().empty());
  }
  return loaded;
}

fe::PluginLoaderOptions required(std::string requirement = {}) {
  fe::PluginLoaderOptions options;
  options.require_signature = true;
  options.signature_requirement = std::move(requirement);
  return options;
}

#ifdef __APPLE__
// A variant of the test plugin next to it (tests/plugins/CMakeLists.txt).
std::string variant(const char* name) {
  return (std::filesystem::path(FE_TEST_PLUGIN_PATH).parent_path() / name).string();
}

void check_refused(const fe::Result<fe::PluginInfo>& loaded, const std::string& status) {
  INFO(loaded.status().to_string());
  CHECK(loaded.status().code() == fe::StatusCode::PermissionDenied);
  CHECK(contains(loaded.status().message(), "lacks the required code signature: " + status));
}

// A copy of `source` with one byte of a string in its code pages changed after signing, next to
// the test plugin (each build directory has its own).
class TamperedCopy {
 public:
  explicit TamperedCopy(const std::string& source) : path_(variant("fe_test_plugin_tampered.so")) {
    std::ifstream in(source, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t at = bytes.find("FlowEngine tests");
    REQUIRE(at != std::string::npos);
    bytes[at] = 'f';
    std::ofstream(path_, std::ios::binary) << bytes;
  }
  TamperedCopy(const TamperedCopy&) = delete;
  TamperedCopy& operator=(const TamperedCopy&) = delete;
  TamperedCopy(TamperedCopy&&) = delete;
  TamperedCopy& operator=(TamperedCopy&&) = delete;
  ~TamperedCopy() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};
#endif

}  // namespace

TEST_CASE("Without a signature requirement nothing is checked") {
  fe::NodeRegistry registry;
  fe::PluginLoader loader(registry);
  const fe::Result<fe::PluginInfo> loaded = loader.load(FE_TEST_PLUGIN_PATH);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->signature.status == fe::PluginSignatureStatus::Unchecked);
  CHECK(loaded->signature.signer.empty());
  const fe::Result<fe::NodeOrigin> origin = registry.origin("fe.test.forward");
  REQUIRE(origin.ok());
  CHECK(origin->signature == "unchecked");

  CHECK(fe::plugin_signature_status_name(fe::PluginSignatureStatus::Unsupported) == "unsupported");
  CHECK(fe::plugin_signature_status_name(fe::PluginSignatureStatus::Invalid) == "invalid");
  fe::PluginSignature signature{fe::PluginSignatureStatus::Signed, "Acme, team ABCDE12345", ""};
  CHECK(signature.to_string() == "signed (Acme, team ABCDE12345)");
}

#ifdef __APPLE__

TEST_CASE("macOS: a required signature refuses unsigned, ad-hoc and tampered libraries") {
  const std::string unsigned_copy = variant("fe_test_plugin_unsigned.so");
  const std::string adhoc_copy = variant("fe_test_plugin_adhoc.so");
  REQUIRE(std::filesystem::exists(unsigned_copy));
  REQUIRE(std::filesystem::exists(adhoc_copy));

  SUBCASE("unsigned") {
    check_refused(load(unsigned_copy, required()), "unsigned");
  }
  SUBCASE("ad-hoc: valid, but no certificate meets any requirement") {
    const fe::Result<fe::PluginInfo> loaded = load(adhoc_copy, required());
    check_refused(loaded, "untrusted (ad-hoc, cdhash ");
    CHECK(contains(loaded.status().message(), "no signing certificate"));
    // The linker's own ad-hoc signature (every arm64 binary) is no different.
    check_refused(load(FE_TEST_PLUGIN_PATH, required()), "untrusted (ad-hoc");
    // A team ID requirement alone implies the check.
    fe::PluginLoaderOptions team;
    team.signature_requirement =
        R"(anchor apple generic and certificate leaf[subject.OU] = "ABCDE12345")";
    check_refused(load(adhoc_copy, team), "untrusted (ad-hoc");
    // Not even a requirement the ad-hoc signature meets (its own cdhash) lets it pass.
    const std::string& message = loaded.status().message();
    const std::size_t at = message.find("cdhash ");
    REQUIRE(at != std::string::npos);
    const std::string cdhash = message.substr(at + 7, 40);
    const fe::Result<fe::PluginInfo> pinned =
        load(adhoc_copy, required("cdhash H\"" + cdhash + "\""));
    check_refused(pinned, "untrusted (ad-hoc, cdhash " + cdhash);
    CHECK(contains(pinned.status().message(), "no signing certificate"));
  }
  SUBCASE("modified after signing") {
    const TamperedCopy tampered(adhoc_copy);
    const fe::Result<fe::PluginInfo> loaded = load(tampered.path(), required());
    check_refused(loaded, "invalid");
  }
  SUBCASE("a requirement the platform cannot parse") {
    const fe::Result<fe::PluginInfo> loaded = load(adhoc_copy, required("this is not (valid"));
    CHECK(loaded.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(contains(loaded.status().message(), "code signing requirement"));
  }
}

TEST_CASE("macOS: an Apple-signed program is Signed; a team requirement it misses is not") {
  // /bin/ls: signed by Apple ("Software Signing"), a valid chain to Apple's root.
  const fe::Result<fe::platform::CodeSignature> apple =
      fe::platform::verify_code_signature("/bin/ls", "");
  REQUIRE(apple.ok());
  INFO(apple->detail);
  CHECK(apple->status == fe::platform::CodeSignatureStatus::Signed);
  CHECK(contains(apple->signer, "Software Signing"));
  const fe::Result<fe::platform::CodeSignature> team = fe::platform::verify_code_signature(
      "/bin/ls", R"(anchor apple generic and certificate leaf[subject.OU] = "ABCDE12345")");
  REQUIRE(team.ok());
  CHECK(team->status == fe::platform::CodeSignatureStatus::Untrusted);
  CHECK(contains(team->detail, "does not meet the requirement"));
  CHECK(fe::platform::verify_code_signature("/no/such/file", "").status().code() ==
        fe::StatusCode::NotFound);
}

TEST_CASE("macOS: the allowlist and a required signature both apply") {
  const fe::Result<std::string> digest = fe::sha256_file(FE_TEST_PLUGIN_PATH);
  REQUIRE(digest.ok());
  fe::PluginLoaderOptions pinned;
  pinned.sha256_allowlist = std::vector<std::string>{*digest};
  // A pin alone is what flowengine-service --safe-mode accepts with --plugin-sha256.
  const fe::Result<fe::PluginInfo> loaded = load(FE_TEST_PLUGIN_PATH, pinned);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->sha256 == *digest);
  CHECK(loaded->signature.status == fe::PluginSignatureStatus::Unchecked);
  // Pinned but not validly signed: refused when a signature is required as well.
  pinned.require_signature = true;
  check_refused(load(FE_TEST_PLUGIN_PATH, pinned), "untrusted");
}

#elif !defined(_WIN32)

TEST_CASE("No code signing API: a required signature refuses every load, the allowlist works") {
  const fe::Result<fe::PluginInfo> loaded = load(FE_TEST_PLUGIN_PATH, required());
  INFO(loaded.status().to_string());
  CHECK(loaded.status().code() == fe::StatusCode::Unimplemented);
  CHECK(contains(loaded.status().message(), "no code signing API"));
  const fe::Result<std::string> digest = fe::sha256_file(FE_TEST_PLUGIN_PATH);
  if (digest.ok()) {
    fe::PluginLoaderOptions pinned;
    pinned.sha256_allowlist = std::vector<std::string>{*digest};
    CHECK(load(FE_TEST_PLUGIN_PATH, pinned).ok());
  }
}

#endif
