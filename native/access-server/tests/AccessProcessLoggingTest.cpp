#include "observability/AccessProcessLogging.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fiber::access_server {
namespace {

// Owns one private temporary directory and removes it with its contents.
class AccessLoggingDirectoryGuard final {
public:
    AccessLoggingDirectoryGuard() {
        std::string pattern = "/tmp/access-process-logging-test-XXXXXX";
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        created_ = ::mkdtemp(buffer.data()) != nullptr;
        if (created_) {
            directory_ = buffer.data();
        }
    }

    AccessLoggingDirectoryGuard(const AccessLoggingDirectoryGuard &) = delete;
    AccessLoggingDirectoryGuard &operator=(const AccessLoggingDirectoryGuard &) = delete;

    ~AccessLoggingDirectoryGuard() {
        if (!created_) {
            return;
        }
        remove_contents();
        (void) ::rmdir(directory_.c_str());
    }

    [[nodiscard]] bool created() const noexcept { return created_; }
    [[nodiscard]] const std::string &directory() const noexcept { return directory_; }

    // Names of the files left in the directory, sorted by readdir order.
    [[nodiscard]] std::vector<std::string> entries() const {
        std::vector<std::string> names;
        if (DIR *handle = ::opendir(directory_.c_str()); handle != nullptr) {
            while (const dirent *item = ::readdir(handle)) {
                const std::string_view name(item->d_name);
                if (name != "." && name != "..") {
                    names.emplace_back(name);
                }
            }
            ::closedir(handle);
        }
        return names;
    }

private:
    void remove_contents() const {
        if (DIR *handle = ::opendir(directory_.c_str()); handle != nullptr) {
            while (const dirent *item = ::readdir(handle)) {
                const std::string_view name(item->d_name);
                if (name != "." && name != "..") {
                    (void) ::unlink((directory_ + "/" + std::string(name)).c_str());
                }
            }
            ::closedir(handle);
        }
    }

    std::string directory_;
    bool created_ = false;
};

bool regular_file_exists(const std::string &path) noexcept {
    struct stat status{};
    return ::stat(path.c_str(), &status) == 0 && S_ISREG(status.st_mode);
}

constexpr AccessProcessLoggingNames kTestNames{
        .console_appender = "access_process_logging_test_stderr",
        .access_appender = "access_process_logging_test_access_log",
};

// None of these cases initializes the process-global LoggerManager: only the
// ProxyExecutorTest access-log cases may do that, and they drive this same
// builder to prove the ledgers reach access.log and access-json.log.

TEST(AccessProcessLoggingTest, EmptyDirectoryDisablesTheAccessAppender) {
    auto logging = make_access_process_logging_config(kTestNames, "");
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->primary_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(logging->access_appender, fiber::log::kInvalidAppenderId);
}

TEST(AccessProcessLoggingTest, UnusableDirectoryDisablesTheAccessAppenderInsteadOfFailing) {
    // A FileAppender open failure would abort LoggerManager::initialize. The
    // builder must probe the path first and hand back a console-only
    // configuration, so the gateway still starts without an access ledger.
    AccessLoggingDirectoryGuard guard;
    ASSERT_TRUE(guard.created());
    const std::string not_a_directory = guard.directory() + "/blocked";
    {
        std::ofstream blocker(not_a_directory, std::ios::binary);
        ASSERT_TRUE(blocker.good());
        blocker << "not a directory";
    }
    ASSERT_TRUE(regular_file_exists(not_a_directory));

    auto logging = make_access_process_logging_config(kTestNames, not_a_directory);
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->primary_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(logging->access_appender, fiber::log::kInvalidAppenderId);
}

TEST(AccessProcessLoggingTest, UsableDirectoryEnablesTheAccessAppender) {
    AccessLoggingDirectoryGuard guard;
    ASSERT_TRUE(guard.created());

    auto logging = make_access_process_logging_config(kTestNames, guard.directory());
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->primary_appender, fiber::log::kInvalidAppenderId);
    EXPECT_NE(logging->access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_TRUE(regular_file_exists(guard.directory() + "/access.log"));
}

TEST(AccessProcessLoggingTest, TrailingSlashDoesNotChangeTheLedgerPath) {
    AccessLoggingDirectoryGuard guard;
    ASSERT_TRUE(guard.created());

    auto logging = make_access_process_logging_config(kTestNames, guard.directory() + "/");
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->access_appender, fiber::log::kInvalidAppenderId);
    // Exactly one ledger exists in the directory: no "<directory>//access.log"
    // sibling is created for the slash-terminated form.
    EXPECT_EQ(guard.entries(), (std::vector<std::string>{"access.log"}));
}

constexpr AccessProcessLoggingNames kJsonNames{
        .console_appender = "access_process_logging_test_stderr",
        .access_appender = "access_process_logging_test_access_log",
        .json_access_appender = "access_process_logging_test_access_json_log",
};

TEST(AccessProcessLoggingTest, JsonLedgerIsAbsentUntilRequested) {
    AccessLoggingDirectoryGuard guard;
    ASSERT_TRUE(guard.created());

    auto logging = make_access_process_logging_config(kJsonNames, guard.directory());
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(logging->json_access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(guard.entries(), (std::vector<std::string>{"access.log"}));
}

TEST(AccessProcessLoggingTest, RequestedJsonLedgerWritesAccessJsonLogInTheSameDirectory) {
    AccessLoggingDirectoryGuard guard;
    ASSERT_TRUE(guard.created());

    auto logging = make_access_process_logging_config(kJsonNames, guard.directory() + "/", /*json_access_log=*/true);
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_NE(logging->json_access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_NE(logging->json_access_appender, logging->access_appender);
    std::vector<std::string> entries = guard.entries();
    std::sort(entries.begin(), entries.end());
    EXPECT_EQ(entries, (std::vector<std::string>{"access-json.log", "access.log"}));
}

TEST(AccessProcessLoggingTest, EmptyDirectoryDisablesTheJsonLedgerToo) {
    auto logging = make_access_process_logging_config(kJsonNames, "", /*json_access_log=*/true);
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->primary_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(logging->access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(logging->json_access_appender, fiber::log::kInvalidAppenderId);
}

TEST(AccessProcessLoggingTest, UnwritableJsonLedgerCostsOnlyTheJsonLines) {
    AccessLoggingDirectoryGuard guard;
    ASSERT_TRUE(guard.created());
    // The probe opens the ledger for appending, which a directory refuses.
    const std::string blocked = guard.directory() + "/access-json.log";
    ASSERT_EQ(::mkdir(blocked.c_str(), 0755), 0);

    auto logging = make_access_process_logging_config(kJsonNames, guard.directory(), /*json_access_log=*/true);
    ASSERT_TRUE(logging) << logging.error().message;
    EXPECT_NE(logging->access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_EQ(logging->json_access_appender, fiber::log::kInvalidAppenderId);
    EXPECT_TRUE(regular_file_exists(guard.directory() + "/access.log"));
    ASSERT_EQ(::rmdir(blocked.c_str()), 0);
}

} // namespace
} // namespace fiber::access_server
