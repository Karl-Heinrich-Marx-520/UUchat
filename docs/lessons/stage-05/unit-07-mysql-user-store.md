# 阶段五单元 7：让注册、登录使用 MySQL

日期：2026 年 11 月 8 日。

本单元只完成账号持久化：注册将账号写入 `uuchat.users`，登录从同一张表读取密码材料；重启 GateServer 后，原账号和用户 ID 仍然存在。SQL 基础和独立读写程序见[单元 6](unit-06-mysql-foundation.md)及其[入门源码讲解](unit-06-mysql-beginner-walkthrough.md)。

## 1. 本次改变的是账号的保存位置

原来的 `UserStore` 同时保存 `unordered_map` 和 `next_user_id_`。注册向容器插入记录并递增计数器，登录从容器读取记录。容器随进程销毁，计数器也会从头开始，因此重启后无法登录原账号。

现在 `UserStore` 仍承担“注册账号、查找账号、验证密码”的职责，但记录保存在 MySQL 中，ID 也由 MySQL 的自增列分配。HTTP 请求字段、注册成功与登录成功的区别、密码派生算法和 ChatServer 认证协议均保留。Qt 继续使用原接口，不需要随保存位置改变而修改。

本单元没有迁移以前的内存账号：旧版本进程退出后，其内存数据已经丢失。接入数据库后需重新注册一次，以后成功写入数据库的账号才能跨重启保留。

对象关系变为：

```text
GateServer 主线程
├── MySqlConfig：启动时读取数据库连接配置
└── io_context.run()：单线程处理 HTTP
    └── Server
        └── LogicSystem
            ├── UserStore
            │   ├── MySqlConnection
            │   │   ├── 独立的 Asio context_
            │   │   └── any_connection → TCP/TLS → MySQL → uuchat.users
            │   ├── insert_user_：本连接的注册语句句柄
            │   └── select_user_：本连接的账号查询语句句柄
            ├── TokenStore → Redis：登录凭据
            └── VarifyClient → 原有 gRPC 服务：保留的验证码接口
```

`UserStore` 的连接上下文和 GateServer 处理 HTTP 的上下文是不同对象。数据库 API 采用同步调用，不启动额外线程，也不需要显式运行数据库上下文的 `run()`。所有账号调用仍在 GateServer 的同一个 I/O 线程上串行执行。

## 2. 启动时先建立存储，再接收请求

从 `server/GateServer/src/main.cpp` 的 `try` 块开始阅读。新增代码从 `UUCHAT_MYSQL_PASSWORD` 取得数据库应用密码，再构造 `MySqlConfig`：

```cpp
const auto* password = std::getenv("UUCHAT_MYSQL_PASSWORD");
if (!password || *password == '\0') {
    throw std::runtime_error("set UUCHAT_MYSQL_PASSWORD before starting GateServer");
}
uuchat::storage::MySqlConfig mysql_config;
mysql_config.password = password;
```

其他连接参数仍使用单元 6 的默认值：`127.0.0.1:3306`、数据库 `uuchat`、MySQL 应用账号 `uuchat_dev`。这是数据库登录身份，不是聊天账号。缺少密码时在程序入口失败，不等首个注册请求到来才发现配置缺失。

配置随后沿 `Server` 构造函数传给 `LogicSystem`，再交给 `UserStore`。对应位置是 `Server.h/.cpp`、`LogicSystem.h/.cpp` 和 `UserStore.h/.cpp`。这些构造参数用 `const MySqlConfig&` 传递，只在构造期间读取；对象没有保存指向 `main()` 局部配置的引用。

`LogicSystem` 的初始化列表新增 `users_(mysql_config)`。成员构造完成之后，才在构造函数体内轮换 Redis 凭据批次并注册路由；`main()` 在 `Server` 构造成功后才调用 `start()`。因而首个 HTTP 请求进入时，账号连接和查询语句已经准备完成。数据库或 Redis 在启动时不可用，会走已有 `main()` 的异常终止边界。

在 `UserStore.h` 中，原来的容器和计数器改成：

```cpp
storage::MySqlConnection connection_;
boost::mysql::statement insert_user_;
boost::mysql::statement select_user_;
```

`UserStore.cpp` 的构造函数按这个声明顺序初始化成员：

```cpp
UserStore::UserStore(const storage::MySqlConfig& config)
    : connection_(config),
      insert_user_(connection_.native().prepare_statement(
          "INSERT INTO users "
          "(username, email, password_salt, password_digest, password_iterations) "
          "VALUES (?, ?, ?, ?, ?)")),
      select_user_(connection_.native().prepare_statement(
          "SELECT id, username, email, password_salt, password_digest, password_iterations "
          "FROM users WHERE username = ?")) {}
```

先有已连接的 `connection_`，才能准备 SQL。准备成功后，两个 `statement` 保存该连接上的语句句柄；后续请求只绑定不同参数并执行。这样不会每处理一个 HTTP 请求就创建并遗留一组服务器端预处理语句。句柄只能用于创建它的连接，不能借给另一条数据库连接。

所有权仍由成员对象表达。服务结束时，`UserStore` 析构，连接随之关闭，服务器释放该连接上的语句资源。关闭连接不会删除此前已提交的账号。

## 3. 注册：数据库成为 ID 的分配者

调用路径保持为 `LogicSystem::handle_register()` → `UserStore::register_user()`。HTTP 层仍先校验 JSON 类型、账号字符、密码长度和选填邮箱，满足约束后才访问存储。

进入 `register_user()` 后，先调用原有 `hash_password(password)`。它为本次注册生成 16 字节随机盐，并用原来的 600,000 次 PBKDF2-HMAC-SHA256 得到 32 字节派生值。本次没有修改算法，也没有把明文密码存入数据库。

然后创建两个按长度访问原数组的视图：

```cpp
const boost::mysql::blob_view salt(password_hash.salt.data(), password_hash.salt.size());
const boost::mysql::blob_view digest(password_hash.digest.data(), password_hash.digest.size());
```

`blob_view` 引用 `password_hash` 内部的字节，不把它们变成以 `\0` 结尾的字符串。`password_hash` 是本函数的局部对象，在同步执行返回前一直存在；这两个视图及其引用的内存在发送参数期间有效。

真正写入发生在：

```cpp
connection_.native().execute(
    insert_user_.bind(username, email, salt, digest, password_hash.iterations), result);
```

这里复用启动时准备好的 INSERT，5 个参数按列顺序绑定。INSERT 的列清单里没有 `id`，因此数据库从 `AUTO_INCREMENT` 分配编号。成功后执行：

```cpp
return static_cast<std::int64_t>(result.last_insert_id());
```

`last_insert_id()` 读取本次 INSERT 响应中的自增 ID，返回给 HTTP 层。Boost.MySQL 用无符号整数表达这个元数据，而当前表的 `id` 是有符号 `BIGINT`，所以这里转换成项目使用的 `int64_t`。`UserStore` 已删除本地计数器，不再计算“下一个 ID”。

本次与单元 6 验证入口有一个关键区别：**注册不执行 `START TRANSACTION` 和 `ROLLBACK`，单条 INSERT 使用新连接默认的自动提交。** 验证入口回滚是为了清理测试数据，真实注册需要保留账号。本单元只有一条写入语句，不额外建立手动事务框架。

### 重复账号为什么交给唯一索引

以前用 `users_.contains(username)` 检查重复，现在由 `users.username` 的唯一索引约束 INSERT。这样即使以后存在其他写入者，数据库也统一执行唯一性约束，不依赖某个进程先查到的状态。

代码只把明确的重复键异常转换成空值：

```cpp
catch (const boost::mysql::error_with_diagnostics& error) {
    if (error.code() == boost::mysql::common_server_errc::er_dup_entry) {
        return std::nullopt;
    }
    throw;
}
```

在当前 INSERT 中，`id` 自动生成，账号名是业务输入中的唯一键，所以该错误对应重复用户名。HTTP 层继续把空值转换成原来的 `409 / 1008`；成功则继续返回 `201` 和数据库分配的 `user_id`。

这里没有先查一次账号再插入，因此重复注册也会先完成一次密码派生。这是本单元为保持单一写入流程作出的取舍。唯一索引是最终判定，查询预检查以后即使加入也不能代替它。重复插入还可能消耗自增编号，业务不能要求 ID 连续。

## 4. 查询：把数据库结果变成独立的 UserRecord

`find_user()` 保留原来的业务含义，但返回类型从指向容器元素的指针改为：

```cpp
std::optional<UserRecord> find_user(const std::string& username);
```

这个变化由所有权决定。以前指针指向 `UserStore` 长期持有的容器元素；现在查询使用局部 `boost::mysql::results`，返回结果行中的指针或视图会在函数结束时悬空。因此必须在返回前，把字段复制成调用方可以独立持有的记录。

函数先执行：

```cpp
boost::mysql::results result;
connection_.native().execute(select_user_.bind(username), result);
if (result.rows().empty()) {
    return std::nullopt;
}
```

这里绑定用户名，执行启动时准备好的 SELECT。唯一索引保证匹配结果至多有一行。空结果表示账号不存在；数据库执行失败会抛异常，不会通过这个分支伪装成账号不存在。

接着按照 SELECT 的列顺序构造记录：

```cpp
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
```

第 0 列复制用户 ID，第 1、2 列分别构造拥有自身存储的 `std::string`。第 3、4 列取得二进制视图，再复制到 `PasswordHash` 的固定数组；当前已建表结构的 `BINARY(16)` 和 `BINARY(32)` 与数组长度对应。第 5 列恢复迭代次数，供登录复用。

可以沿作用域理解这些对象：

```text
result 拥有本次查询数据
  ├── row 是其行视图
  ├── salt / digest 引用其字节
  └── 复制字段 → user 拥有字符串、数组和整数
                     └── 返回 optional<UserRecord>
result 销毁，返回的用户记录仍然有效
```

查询结果和业务记录分开后，`authenticate()` 无须知道 `results` 的生命周期。`find_user()` 与 `authenticate()` 也去掉了原来的 `const`，因为读取账号现在会实际执行连接操作，而不只是读取一个内存容器。HTTP 路由接口保持原样。

## 5. 登录：复用数据库里的盐和用户 ID

`LogicSystem::handle_login()` 仍先校验输入，再调用 `users_.authenticate(username, password)`。`authenticate()` 内部从：

```cpp
const auto* user = find_user(username);
```

改为：

```cpp
const auto user = find_user(username);
```

`user` 现在是持有完整记录的 `optional`。无记录时返回空值；有记录时，原有 `derive_password(password, user->password_hash)` 使用数据库取回的盐和迭代次数，重新计算候选派生值，再逐字节比较全部 32 字节。登录不能生成新盐，否则同一密码也无法与注册时的结果比较。

密码匹配后返回 `user->id`，不再创建任何新 ID。HTTP 层用这个稳定的 ID 向 Redis 签发 Token，然后返回原来的登录响应。ChatServer 继续根据 `user_id/token` 校验并绑定 Session，没有增加 SQL 查询或修改 ILV 协议。

完整数据路径可以复述为：

```text
注册：HTTP 输入 → 新盐与派生值 → MySQL 持久化 → 数据库 ID → 注册响应
登录：HTTP 输入 → MySQL 记录 → 原盐重新派生 → 密码比较 → Redis Token → 登录响应
认证：Qt / TCP 客户端 → user_id + Token → ChatServer → Redis 校验 → 绑定 Session
```

GateServer 每次启动仍调用 `begin_account_epoch()`，使之前签发的 Token 失效。本次只改变账号存储：重启后账号仍在，但客户端要重新登录取得新 Token。已认证的 Session 不会因此自动断开，这仍是现有策略的边界。

## 6. 存储故障怎样返回给客户端

`UserStore` 只转换重复用户名这一个可解释的业务错误。其他 MySQL 服务器错误或连接错误继续抛出，由 `LogicSystem::handle_post()` 的路由边界捕获 `boost::system::system_error`，返回 `503 / 1004`。Boost.MySQL 的诊断异常继承这个异常类型，所以服务器拒绝执行和网络断开都能到达这个边界。

注册的空返回值表示重复用户名；登录的空返回值表示不存在或密码不匹配；数据库不可用则是异常路径。这些含义保持分开，客户端不会在数据库断连时误收到“账号不存在”。

日志只记录错误码说明，不把 SQL、密码材料或完整 Token 返回给客户端。已有 Redis Token 写入失败仍在签发位置转换成 `503 / 1004`；密码算法自身失败继续走原有程序入口边界，不在每层重复捕获。

本单元没有自动重连：连接中断后，相关请求返回 503；MySQL 恢复后需要重启 GateServer 以重新建立连接和准备语句。也没有超时、重试或连接池扩展，同步数据库等待会占用当前 HTTP 处理线程。这些限制不影响本次持久化目标，但不能把这版实现当作高并发数据库访问方案。

## 7. 构建为什么还涉及 gRPC DLL

`server/GateServer/CMakeLists.txt` 新增 `add_subdirectory(../common/mysql mysql)`，并让 GateServer 链接 `UuchatMysql`。该库通过 Boost.MySQL 引入 OpenSSL，因此本次构建使用 vcpkg 工具链查找匹配的 MSVC 依赖并复制运行时 DLL。

现有 gRPC 静态库使用 BoringSSL。为让这套依赖与主程序的 OpenSSL 保持清晰边界，CMake 将原来的 `VarifyClient.cpp` 和生成的 gRPC 源码放进 `GateVarifyRpc.dll`，把 gRPC/BoringSSL 库仅链接到这个 DLL。主程序只链接它的导入库；`VarifyClient.h` 已经用 Pimpl 隐藏 gRPC 类型，业务调用接口没有改变。

DLL 的头文件搜索目录使用原有 gRPC 源码树，补上 protobuf 的 `utf8_range` 目录；主程序使用 Boost 和 vcpkg 的头文件，不再把 BoringSSL 目录带入数据库编译。这次没有重写或扩展验证码业务。

MSVC 构建、启动命令及必需的本地环境见 [GateServer README](../../../server/GateServer/README.md)。启动时必须同时有 MySQL 和 Redis；注册登录仍不要求启动 VarifyGrpcServer。把 EXE 单独复制到别处时，还需要同目录的 `GateVarifyRpc.dll` 及构建复制的依赖 DLL。

## 8. 本单元实际验证与当前边界

MSVC x64 Release 构建通过。真实 HTTP 注册得到用户 ID `10002`，数据库中的盐和派生值分别为 16、32 字节，迭代次数为 `600000`；重启 GateServer 后，原密码登录仍返回 `10002`。重复账号返回 `409 / 1008`，错误密码与不存在的账号返回 `401 / 1010`。重启后新登录签发的 Token 通过真实 ChatServer TCP 认证和回显。仅断开测试 GateServer 的数据库连接后，注册和登录返回 `503 / 1004`，健康检查仍返回 200；缺少数据库密码时启动失败。临时账号已删除，测试启动的 GateServer 和 ChatServer 正常退出。现有 gRPC 头文件仍产生弃用警告，不影响本次构建。

由于本次调整了 gRPC 链接边界，还实际启动已有 VarifyGrpcServer，通过新 DLL 完成原有验证码生成与校验调用各一次，确认保留接口可用。

本机已验证账号跨 GateServer 重启保留；本次未重启 MySQL 服务或重新操作 Qt 窗口。之前的 Qt 请求响应契约不变。消息落库、离线投递、双用户转发和聊天界面均留在后续单元，本单元停在这里等待阅读与验收。
