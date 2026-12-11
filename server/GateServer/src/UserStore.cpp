#include "UserStore.h"

#include <boost/mysql/blob_view.hpp>
#include <boost/mysql/common_server_errc.hpp>
#include <boost/mysql/error_with_diagnostics.hpp>
#include <boost/mysql/is_fatal_error.hpp>
#include <boost/mysql/results.hpp>

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <memory>
#include <stdexcept>

namespace uuchat::gate {

namespace {

// 注册与登录共用派生算法；参数按值复制，登录时复用原盐而不生成新盐。
PasswordHash derive_password(std::string_view password, PasswordHash result) {
    // 第 1 步：打开 HMAC-SHA256 提供程序，用 RAII 关闭句柄。
    BCRYPT_ALG_HANDLE raw_algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&raw_algorithm, BCRYPT_SHA256_ALGORITHM, nullptr,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0) {
        throw std::runtime_error("password hash provider unavailable");
    }
    const auto close_algorithm = [](void* algorithm) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
    };
    const std::unique_ptr<void, decltype(close_algorithm)> algorithm(
        raw_algorithm, close_algorithm);

    // 第 2 步：按传入的盐与迭代次数覆盖副本的 digest，不改账号表中的原值。
    const auto status = BCryptDeriveKeyPBKDF2(
        algorithm.get(),
        reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())),
        static_cast<ULONG>(password.size()), result.salt.data(),
        static_cast<ULONG>(result.salt.size()), result.iterations,
        result.digest.data(), static_cast<ULONG>(result.digest.size()), 0);
    if (status < 0) {
        throw std::runtime_error("password derivation failed");
    }
    return result;
}

// 注册才生成新盐；CNG 失败交给 main 的终止边界报告。
PasswordHash hash_password(std::string_view password) {
    PasswordHash parameters{};
    if (BCryptGenRandom(nullptr, parameters.salt.data(),
                        static_cast<ULONG>(parameters.salt.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw std::runtime_error("password salt generation failed");
    }
    return derive_password(password, parameters);
}

} // namespace

// 启动时连接数据库并准备两条语句，失败交给启动边界。
UserStore::UserStore(const storage::MySqlConfig& config)
    : connection_(config) {
    prepare_statements();
}

// 语句属于当前数据库会话，连接重建后必须重新准备。
void UserStore::prepare_statements() {
    insert_user_ = connection_.native().prepare_statement(
          "INSERT INTO users "
          "(username, email, password_salt, password_digest, password_iterations) "
          "VALUES (?, ?, ?, ?, ?)");
    select_user_ = connection_.native().prepare_statement(
          "SELECT id, username, email, password_salt, password_digest, password_iterations "
          "FROM users WHERE username = ?");
}

// 只在真实连接或协议致命错误后标记失效，普通 SQL 错误保持连接可用。
void UserStore::note_storage_error(const boost::system::error_code& error) {
    if (boost::mysql::is_fatal_error(error)) {
        database_ready_ = false;
    }
}

// 后续账号请求触发恢复；重连或准备失败时不开放半成品语句。
void UserStore::ensure_ready() {
    if (!database_ready_) {
        connection_.reconnect();
        prepare_statements();
        database_ready_ = true;
    }
}

// 单条 INSERT 使用连接默认的自动提交；用户名唯一索引负责拒绝重复注册。
std::optional<std::int64_t> UserStore::register_user(std::string username,
                                                   std::string_view password,
                                                   std::string email) {
    // 第 1 步：必要时恢复连接和语句，再派生密码。
    ensure_ready();
    const auto password_hash = hash_password(password);
    const boost::mysql::blob_view salt(password_hash.salt.data(), password_hash.salt.size());
    const boost::mysql::blob_view digest(password_hash.digest.data(), password_hash.digest.size());
    boost::mysql::results result;

    // 第 2 步：不传 id，由数据库生成；只把明确的唯一键冲突转换成业务空值。
    try {
        connection_.native().execute(
            insert_user_.bind(username, email, salt, digest, password_hash.iterations), result);
    } catch (const boost::mysql::error_with_diagnostics& error) {
        if (error.code() == boost::mysql::common_server_errc::er_dup_entry) {
            return std::nullopt;
        }
        throw;
    }

    // 第 3 步：只在 INSERT 成功后返回本次 ID；BIGINT 列的取值范围是 int64。
    return static_cast<std::int64_t>(result.last_insert_id());
}

// results 拥有查询数据；返回前把字段复制到 UserRecord，避免局部结果销毁后悬空。
std::optional<UserRecord> UserStore::find_user(const std::string& username) {
    // 第 1 步：必要时恢复连接；唯一索引使同名查询至多返回一行。
    ensure_ready();
    boost::mysql::results result;
    connection_.native().execute(select_user_.bind(username), result);
    if (result.rows().empty()) {
        return std::nullopt;
    }

    // 第 2 步：列顺序与 SELECT 一致；BINARY(16/32) 对应 PasswordHash 的固定数组。
    const auto row = result.rows().front();
    UserRecord user{
        row.at(0).as_int64(), std::string(row.at(1).as_string()),
        std::string(row.at(2).as_string()), {}};
    const auto salt = row.at(3).as_blob();
    const auto digest = row.at(4).as_blob();
    std::copy(salt.begin(), salt.end(), user.password_hash.salt.begin());
    std::copy(digest.begin(), digest.end(), user.password_hash.digest.begin());
    user.password_hash.iterations = row.at(5).as_uint64();
    return user;
}

// 先查账号，再按原参数派生候选值；只返回身份，不把密码材料交给 HTTP 层。
std::optional<std::int64_t> UserStore::authenticate(const std::string& username,
                                                  std::string_view password) {
    const auto user = find_user(username);
    if (!user) {
        return std::nullopt;
    }
    const auto candidate = derive_password(password, user->password_hash);
    // 比较遍历全部 32 字节，不在首个不同字节处提前返回。
    unsigned int difference = 0;
    for (std::size_t index = 0; index < candidate.digest.size(); ++index) {
        difference |= candidate.digest[index] ^ user->password_hash.digest[index];
    }
    return difference == 0 ? std::optional<std::int64_t>(user->id) : std::nullopt;
}

} // namespace uuchat::gate
