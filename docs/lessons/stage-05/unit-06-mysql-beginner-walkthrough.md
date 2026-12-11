# 阶段五单元 6：从零读懂 MySQL 连接与读写代码

本文配合单元 6 的 4 个核心文件阅读：连接接口 `server/common/mysql/MySqlConnection.h`、连接实现 `server/common/mysql/MySqlConnection.cpp`、建表脚本 `server/common/mysql/schema/001_users.sql` 和验证入口 `server/common/mysql/tests/MySqlConnectionTest.cpp`。构建配置在同目录 `CMakeLists.txt`，本文最后简要说明它的作用。

先记住本单元的边界：MySQL 是一个独立运行的数据库服务，C++ 程序是连接它的客户端。当前 C++ 程序能够连接数据库、插入一条测试记录、查询并核对字段、回滚测试记录；GateServer 的注册和登录仍使用内存账号，所以此时关闭服务再启动，并不会让已有业务账号从 MySQL 恢复。

## 先把数据库想成几层

本机开发环境中，`mysqld.exe` 是数据库服务进程。它接收客户端连接、执行 SQL、管理数据表和事务，并把已提交的数据保存在自己的数据目录中。C++ 程序里的 `boost::mysql::any_connection` 代表客户端连接，不是数据库本身，也不把数据库文件装进 C++ 对象。

可以把数据组织关系看成：

```text
MySQL 服务进程（mysqld.exe）
└── 数据库 uuchat
    └── 表 users
        ├── 列：id、username、email、password_salt、password_digest、password_iterations
        └── 行：一条条用户记录
```

“数据库”在 MySQL 里也常被称为 schema。`uuchat` 是存放聊天项目数据的命名空间，`users` 是其中的一张表。列规定每条记录包含什么字段及字段类型；行是某个具体用户的数据。这个层次和 C++ 对象要区分：`MySqlConnection` 是程序运行期间的对象，`users` 表由 MySQL 服务管理，`id` 是表中一列的值。

本单元有 3 个容易混淆的名称：

| 名称 | 当前值 | 用途 |
|---|---|---|
| MySQL 数据库名 | `uuchat` | 连接后访问哪个数据库 |
| MySQL 登录账号 | `uuchat_dev` | 客户端连接 MySQL 时向服务器证明身份 |
| 聊天账号名 | `unit06_probe` | 验证程序写入 `users.username` 的测试数据 |

数据库登录账号不等于聊天用户。前者是数据库管理员创建并授权的服务凭据；后者是表里的一条业务记录。验证程序从环境变量 `UUCHAT_MYSQL_PASSWORD` 读取 MySQL 登录密码，不把密码写死在源码或命令行里。

## 先建库建表，再运行 C++

`schema/001_users.sql` 负责准备数据库结构：

```sql
CREATE DATABASE IF NOT EXISTS uuchat
    CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin;
USE uuchat;

CREATE TABLE IF NOT EXISTS users (
    id BIGINT NOT NULL AUTO_INCREMENT,
    username VARCHAR(32) NOT NULL,
    email VARCHAR(254) NOT NULL DEFAULT '',
    password_salt BINARY(16) NOT NULL,
    password_digest BINARY(32) NOT NULL,
    password_iterations BIGINT UNSIGNED NOT NULL,
    PRIMARY KEY (id),
    UNIQUE KEY uq_users_username (username)
) ENGINE = InnoDB AUTO_INCREMENT = 10001
    DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin;
```

`CREATE DATABASE` 建立名为 `uuchat` 的数据库，`IF NOT EXISTS` 表示它已经存在时不因重复创建而报错。`USE uuchat` 让后续建表语句作用于这个库。`CREATE TABLE` 定义 `users` 表的列、类型和约束。这个 SQL 脚本由管理员在 MySQL 客户端中执行；C++ 连接构造函数不会自动建库、创建 MySQL 用户、执行这个脚本或修改表结构。`IF NOT EXISTS` 也不是结构升级工具：将来表定义改变时，需要明确编写数据库迁移。

逐列看表结构：

| 定义 | 在本表中的含义 |
|---|---|
| `id BIGINT NOT NULL AUTO_INCREMENT` | 64 位整数用户 ID，不允许为空，由 MySQL 自动分配 |
| `username VARCHAR(32) NOT NULL` | 最多 32 个字符的账号名，不能是 SQL `NULL` |
| `email VARCHAR(254) NOT NULL DEFAULT ''` | 邮箱字段不能是 `NULL`；插入时省略它会使用空字符串 |
| `password_salt BINARY(16)` | 固定 16 字节的二进制盐 |
| `password_digest BINARY(32)` | 固定 32 字节的二进制派生结果 |
| `password_iterations BIGINT UNSIGNED` | 非负的 64 位迭代次数 |
| `PRIMARY KEY (id)` | 用 `id` 唯一标识每一行，并为主键查询提供索引 |
| `UNIQUE KEY uq_users_username (username)` | 由数据库保证账号名不重复 |

`NOT NULL` 和空字符串不是一回事：`NULL` 表示没有这个值，`''` 是长度为 0 的字符串。本项目约定邮箱可选，所以列的默认值是空字符串。`AUTO_INCREMENT = 10001` 让初始用户 ID 从项目约定的范围开始分配；回滚或失败操作可能消耗编号，因此 ID 不保证连续。它只标识数据库用户，和早先的 Session UUID、登录 Token 都不是同一种身份。

`VARCHAR` 用来保存文本，`BINARY` 用来保存固定长度字节。盐和派生结果不是普通文字：二进制中可能包含 `0x00`，它不会像 C 字符串那样表示结束；也可能有 `0xff` 这样的字节。`InnoDB` 是本表使用的存储引擎，支持本例的事务。`utf8mb4` 支持完整 Unicode 文本；`utf8mb4_0900_bin` 使用二进制式比较规则，使账号名比较区分大小写，和当前内存账号表的语义相符。

## C++ 连接对象是什么

看 `MySqlConnection.h` 中的配置和成员：

```cpp
struct MySqlConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 3306;
    std::string username = "uuchat_dev";
    std::string password;
    std::string database = "uuchat";
};

class MySqlConnection final {
    boost::asio::io_context context_;
    boost::mysql::any_connection connection_;
};
```

`MySqlConfig` 是连接参数的普通 C++ 数据对象，默认指向本机 MySQL 常用端口和项目数据库。密码没有默认值，调用者要从合适的外部配置取得后传入。`context_` 是 Boost.Asio I/O 对象使用的执行上下文；它不是数据库服务器，也不意味着程序已经启动了一个 I/O 线程。

成员按声明顺序构造、按相反顺序析构。因而 `context_` 先构造，`connection_` 才能以它为上下文构造；对象销毁时，连接先于上下文销毁。连接对象不可复制，表达的是一份明确的连接所有权。当前调用路径是同步的、串行的，一个连接由一个 `MySqlConnection` 对象持有；本单元没有连接池，也没有把同一连接交给并发任务。

`MySqlConnection.cpp` 的构造函数把配置转换成 Boost.MySQL 所需的连接参数，然后调用 `connection_.connect(params)`。这个调用建立客户端与 MySQL 服务间的 TCP/TLS 连接，并完成数据库账号认证和选库。成功返回后，调用方才能通过该连接执行 SQL；失败会以异常返回到入口的 `try/catch`。代码设置 `ssl_mode::require`，表示要求 TLS 加密连接；当前本地开发设置尚未配置 CA 信任和服务器身份验证。

接口 `native()` 返回底层连接的引用。引用只是访问入口，不把连接所有权转出去；它必须在 `MySqlConnection` 仍存活期间使用。当前实现直接暴露 Boost.MySQL 连接，是为了让这个小单元的 SQL 流程可见，没有再包一层通用数据库框架。

这条路径采用同步 API，因此每次调用都会等连接或 SQL 操作完成后才执行下一句。`io_context` 仍是 `any_connection` 所需的 Asio 上下文，但没有异步回调要由 `run()` 驱动，也没有新增线程。未来若把数据库调用放进在线服务，需要重新安排调用线程；同步 SQL 可能阻塞该线程，且同一连接不应被多个并发操作同时使用。

## 顺着验证程序走一遍

入口 `MySqlConnectionTest.cpp::main()` 是本单元的完整客户端流程。它不启动聊天服务，也不创建正式账号。下面按程序执行顺序说明状态如何变化。

### 1. 取得密码并创建连接

```cpp
const auto* password = std::getenv("UUCHAT_MYSQL_PASSWORD");
if (!password || *password == '\0') {
    throw std::runtime_error("set UUCHAT_MYSQL_PASSWORD before running");
}
uuchat::storage::MySqlConfig config;
config.password = password;
uuchat::storage::MySqlConnection connection(config);
auto& database = connection.native();
boost::mysql::results result;
```

程序先检查环境变量存在且非空；否则没有可用密码，直接以异常退出到入口错误处理。随后用默认值创建配置，只补上密码，构造 `connection`。构造成功时，连接已建立。`database` 是底层连接的引用，仍由 `connection` 拥有。`result` 是这次 SQL 响应的接收对象，后面的每次执行都会把新的响应写入它。

### 2. 准备测试数据并开始事务

```cpp
const std::string username = "unit06_probe";
const std::string email;
boost::mysql::blob salt(16, 0x1a);
boost::mysql::blob digest(32, 0x5b);
salt.front() = 0;
digest.back() = 0xff;
const std::uint64_t iterations = 600000;
database.execute("START TRANSACTION", result);
```

程序在 C++ 内存中准备一组测试值：账号名、空邮箱、16 字节盐、32 字节派生值和迭代次数。盐首字节改成 `0x00`，派生值末字节改成 `0xff`，这样往返检查能发现二进制读写被错误地当作文本处理。它们只是固定测试材料，不是实际密码经过 PBKDF2 计算出的结果。

`START TRANSACTION` 开始一个显式事务。后面的 INSERT 在当前连接的这个事务里执行，尚未提交。MySQL 通常启用自动提交；本例明确开始事务，因而最后要由 `COMMIT` 保留或 `ROLLBACK` 撤销。建库建表脚本是在另一个管理员操作中执行，不属于这条测试事务。

### 3. 准备 INSERT、绑定值并执行

```cpp
const auto insert = database.prepare_statement(
    "INSERT INTO users "
    "(username, email, password_salt, password_digest, password_iterations) "
    "VALUES (?, ?, ?, ?, ?)");
database.execute(insert.bind(username, email, salt, digest, iterations), result);
const auto id = result.last_insert_id();
```

这段 SQL 分成列清单和值清单：5 个 `?` 按位置对应 5 个字段。相邻的 C++ 字符串字面量会在编译时拼成一条 SQL 文本；它们不是多条 SQL。`prepare_statement()` 先让服务器准备带占位符的语句，返回可供后续执行的语句对象。`bind(...)` 将这次执行的 5 个值与占位符对应起来。`execute(...)` 才把这次参数化请求交给数据库执行 INSERT。

参数值作为数据传递，而不是拼接进 SQL 文本。这既避免把账号内容误当 SQL 语法，也让语句结构和数据值分开。执行成功后，MySQL 在当前事务中新增一行，并分配 `id`。`last_insert_id()` 从刚才 INSERT 的响应中取出这次分配的 ID，立即复制到普通整数 `id`；因为复用 `result` 执行下一条语句时，INSERT 响应会被新的查询结果覆盖。

这里 `prepare_statement`、`bind` 和 `execute` 是不同步骤：准备的是语句结构，绑定的是本次参数，执行才产生数据库操作。不要把 `bind` 理解成已经写入数据库。

### 4. SELECT 并检查每个字段

```cpp
const auto select = database.prepare_statement(
    "SELECT id, username, email, password_salt, password_digest, password_iterations "
    "FROM users WHERE id = ?");
database.execute(select.bind(id), result);
if (result.rows().size() != 1) {
    throw std::runtime_error("inserted user was not found");
}
const auto row = result.rows().front();
```

SELECT 的列清单明确了结果顺序：`id` 是第 0 列，`username` 是第 1 列，依次到 `password_iterations` 第 5 列。`WHERE id = ?` 用刚才复制出来的 ID 定位记录。因为 INSERT 和 SELECT 在同一连接、同一事务中，当前连接可以读到自己尚未提交的写入。

`row.at(index)` 根据**查询结果列的位置**读取字段，并不会按 C++ 成员名或数据库表的任意顺序自动匹配。代码对每列调用适合类型的访问函数：

| 表达式 | 含义 |
|---|---|
| `row.at(0).as_int64()` | 读取有符号 64 位用户 ID |
| `row.at(1).as_string()` | 读取账号名 |
| `row.at(2).as_string()` | 读取邮箱 |
| `row.at(3).as_blob()` | 读取盐的二进制视图 |
| `row.at(4).as_blob()` | 读取派生值的二进制视图 |
| `row.at(5).as_uint64()` | 读取无符号迭代次数 |

`as_string()`、`as_blob()` 等是解释已经收到的结果字段，不会再发送 SQL。`result.rows().size() != 1` 检查这次按主键查询是否恰好得到一行；不符合预期就抛异常，由入口报告失败。

`result` 拥有查询返回的数据。`row`、`stored_salt`、`stored_digest` 访问的是这批结果中的行和字节视图，不是独立拷贝。当前代码立即逐字段比较，并在下一次 `execute()` 覆盖 `result` 之前完成使用。若要把查询数据留给业务代码长期保存，应复制到业务对象自己拥有的 `std::string`、字节容器或整数中。

二进制部分使用 `std::equal` 比较数据库返回的字节和原始测试容器。字符串不能可靠表达任意二进制数据：`0x00` 在字符串场景里容易被误当作结束符，按长度保存和比较的 blob 则保留全部字节。其余比较同时核对 ID、账号、邮箱和迭代次数，以确认列映射与数据类型都符合预期。

### 5. 回滚、确认清理并关闭

```cpp
database.execute("ROLLBACK", result);
database.execute(select.bind(id), result);
if (!result.rows().empty()) {
    throw std::runtime_error("probe row remained after rollback");
}
database.close();
```

`ROLLBACK` 撤销本事务中的 INSERT。程序随后用相同 ID 再查一次；结果为空才说明测试行已被撤销。自增编号不一定回收，所以即使回滚后表里没有该行，之后新记录的 ID 也可能跳过这个数字。

核对成功后，`close()` 正常关闭数据库连接并释放连接相关资源。若执行中途抛出异常，栈展开会销毁 `connection`，RAII 仍会释放客户端连接；MySQL 检测到连接断开后会回滚未提交事务。入口最后的两个 `catch` 是程序错误边界：数据库诊断异常会同时打印客户端错误和服务器消息，其他标准异常打印自身说明并返回非零状态。

## 把整条执行链连起来

```text
管理员准备 MySQL、创建数据库和 users 表
             │
             ▼
MySqlConnectionTest 从环境变量取得 MySQL 密码
             │
             ▼
MySqlConnection 持有 Asio context_ 和 any_connection
             │
             ▼
连接 MySQL → START TRANSACTION → INSERT → 取得自增 ID
             │
             ▼
按 ID SELECT → 将文本、整数、二进制字段与输入逐项比较
             │
             ▼
ROLLBACK → 再查询确认无行 → close → 程序退出
```

这是一条验证连接和数据读写能力的流程。真实注册时，通常需要在验证成功后提交事务，并让注册业务处理唯一用户名冲突、失败响应和用户 ID；本单元没有实现这些业务接入。

## CMake 在这里负责什么

`server/common/mysql/CMakeLists.txt` 将连接代码编译为可复用的 `UuchatMysql` 静态库，并为独立配置此目录时创建 `MySqlConnectionTest`。它要求 MSVC、C++20 和 Boost.MySQL 1.91.0，Boost.MySQL、OpenSSL 等链接依赖通过 vcpkg 提供。静态库只表示项目自己的连接封装被打包为静态库，不表示 MySQL 服务被打进 EXE，也不表示所有第三方库都是静态链接。

构建只是把 C++ 源码编译、链接成程序，不会自动启动 `mysqld.exe`，也不会自动执行 `001_users.sql`。运行验证程序之前，需要 MySQL 服务已经运行、数据库和表已经准备好，并且应用账号有读写权限。这几个动作分属不同对象和时间：

1. 管理员初始化 MySQL 数据目录并启动数据库服务。
2. 管理员执行 schema 脚本创建 `uuchat.users`，并授权应用账号。
3. CMake/MSVC 构建客户端程序。
4. 运行时设置应用密码环境变量，启动验证程序，由它连接并执行 SQL。

单元 6 的上一份教学文档记录了本机依赖、构建命令和实际验证结果；本补充文档重点解释 MySQL 与 C++ 源码概念，不重复展开本机环境准备细节。该单元的验证曾以 MSVC x64 Release 连接真实 MySQL 完成插入、查询和回滚；这份文档本身没有重新运行数据库测试。
