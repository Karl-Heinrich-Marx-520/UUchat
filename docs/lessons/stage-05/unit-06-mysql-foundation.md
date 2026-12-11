# 阶段五单元 6：连接 MySQL 与用户表读写

日期：2026 年 11 月 8 日。

本单元把 MySQL 的存储基础提前到用户间转发之前：建立独立的本地开发实例、与 MSVC 匹配的 C++ 依赖，以及后续可以复用的连接对象和用户表。目标是先理解并跑通“连接数据库 → 发送预处理语句 → 写入 → 查询 → 释放连接”。

当前 GateServer 的 `UserStore` 仍使用内存表；本单元没有把注册、登录接入数据库，也没有实现消息落库或离线投递。独立验证入口在事务内写入测试行，查询核对后回滚，不创建业务账号。下一单元再把已经跑通的数据库操作接到真实注册、登录路径。

## 1. 数据库解决什么问题，在线索引仍负责什么

上一单元的 `online_sessions_` 回答的是“某个用户现在对应哪些 TCP 连接”。其中的 UUID 只标识连接；连接断开后，索引必须删除这条记录。它不适合长期保存账号、接收方身份或待收消息。

MySQL 保存的是需要跨进程重启保留的数据。后续账号和消息都以稳定的用户 ID 关联；消息即使暂时找不到在线连接，也可以先保存，等接收方上线后再尝试投递。要实现这一点，除了有数据库，还需要后续明确消息 ID、保存时机、接收确认与待投递状态，不能把“建好数据库”等同于“已支持离线消息”。

因此，本次只准备连接与用户表，先为账号持久化建立真实基础。`sessions_` 和 `online_sessions_` 的类型、strand 与注销流程保持原样。

## 2. 三个角色和依赖选择

本次选择 Boost.MySQL 1.91.0，与现有 Boost.Asio 技术栈一致；它直接实现 MySQL 客户端协议，不需要链接参考目录中的旧 Connector/C++ DLL。它依赖 OpenSSL 和编译后的 Boost.Charconv，因此“已经有 Boost 头文件”并不代表已经具备全部链接依赖。

参考目录的 `MysqlMgr`、`MysqlDao` 用于理解连接与业务存储的职责，但其中的单例、连接池和后台检查线程不作为本单元的实现模板。目前只有一个独立入口串行执行 SQL，一条连接就能说明核心流程。

运行时的对象关系是：

```text
MySqlConnectionTest 的主线程
  └─ MySqlConnection
       ├─ io_context context_
       └─ any_connection connection_
            └─ TCP + TLS → 独立 mysqld 进程 → uuchat.users
```

`io_context` 是客户端 I/O 对象所需的执行上下文，不是 MySQL 服务器，也不自动代表一个线程。本单元使用同步 `connect()` 和 `execute()`：调用线程等到操作完成才继续，因此没有新增 worker，也不需要调用 `context_.run()` 驱动异步回调。MySQL 服务器则是另一个独立进程，负责 SQL、索引、事务和磁盘数据。

同步入口用于建立清楚的学习边界。以后接入在线服务时，要再确定数据库操作由哪个线程串行调用，不能直接从多个 I/O worker 并发使用同一条连接，也不能把这次独立程序的同步调用当成已经解决了服务端阻塞问题。

## 3. 先沿连接对象阅读所有权

打开 `server/common/mysql/MySqlConnection.h`。`MySqlConfig` 只保存地址、账号、密码和数据库名；默认连接 `127.0.0.1:3306` 的 `uuchat`，应用账号为 `uuchat_dev`，密码由调用方提供。它没有读取参考配置，也没有在源码内嵌凭据。

连接对象最重要的是成员顺序：

```cpp
boost::asio::io_context context_;
boost::mysql::any_connection connection_;
```

C++ 按成员声明顺序构造，按相反顺序析构。先有 `context_`，构造函数才能通过 `connection_(context_)` 创建连接；离开作用域时，连接先释放，上下文后释放。这里不需要 `shared_ptr`：同步调用没有把对象交给尚未完成的异步回调，一个局部对象就能表达全部所有权。禁止复制则明确了“一对象、一连接”的关系。

再看 `MySqlConnection.cpp` 的构造函数。它把配置写入 `connect_params`，用 `server_address.emplace_host_and_port()` 指定地址，然后指定数据库账号、密码和库名。最后的 `connection_.connect(params)` 完成 TCP 建连、TLS 协商、数据库身份校验与选库；成功返回后，调用方才可以执行 SQL，失败则把异常交给程序入口报告。

本地 MySQL 自动生成开发证书，连接设置 `ssl_mode::require` 要求 TLS。本单元尚未配置受信任 CA 和服务器身份校验，这与当前仅监听本机的开发实例相对应；不要把它描述为已完成部署环境的证书校验。

`native()` 返回底层连接的引用，让本单元的 SQL 路径直接可读，而不是再包一层通用查询框架。引用不转移所有权，也不得比 `MySqlConnection` 活得更久。正常路径会显式调用底层 `close()`；异常离开作用域时，底层连接的析构仍会关闭传输资源。

## 4. users 表怎样对应现有账号数据

查看 `server/common/mysql/schema/001_users.sql`，并对照现有 `server/GateServer/include/UserStore.h` 中的 `UserRecord` 和 `PasswordHash`：

| 数据 | SQL 列 | 设计作用 |
|---|---|---|
| `UserRecord::id` | `id BIGINT AUTO_INCREMENT` | 长期用户身份，由数据库分配；不是 Session UUID |
| `username` | `VARCHAR(32)`，唯一索引 | 对应现有 3–32 个 ASCII 字符的接口约束，数据库保证唯一性 |
| `email` | `VARCHAR(254)`，默认空字符串 | 保留邮箱可选的现有约定，不额外施加邮箱唯一规则 |
| `PasswordHash::salt` | `password_salt BINARY(16)` | 原样保存 16 字节随机盐 |
| `PasswordHash::digest` | `password_digest BINARY(32)` | 原样保存 32 字节 PBKDF2-HMAC-SHA256 派生值 |
| `PasswordHash::iterations` | `password_iterations BIGINT UNSIGNED` | 保存计算参数，登录时必须复用原参数 |

表使用 `utf8mb4_0900_bin` 比较规则，使用户名区分大小写，避免默认大小写不敏感的比较规则悄悄改变现有 `unordered_map<string, ...>` 的账号语义。SQL 的唯一索引负责拒绝同名记录；HTTP 层的格式检查仍需保留，不能用数据库列长度代替输入校验。

密码材料以二进制保存，不把随机盐和派生值当作以 `\0` 结尾的文本，也不增加十六进制编码转换。本单元没有改密码算法；验证入口中的固定字节只是检测二进制往返的测试材料，不是可登录的密码记录。

自增从 `10001` 开始是沿用项目已有 ID 范围。自增 ID 保证唯一分配，不保证连续：事务回滚、失败插入等都可能消耗编号，业务不能靠“上一个 ID + 1”推断下一账号。

建库 SQL 由管理员执行，应用账号只需要 `uuchat` 库的 `SELECT`、`INSERT`、`UPDATE`、`DELETE` 权限。`CREATE TABLE IF NOT EXISTS` 方便首次建表时重用命令，但不会升级已经存在的表结构；以后有字段变更再编写对应迁移。

## 5. 按执行顺序读一次真实写入与查询

入口是 `server/common/mysql/tests/MySqlConnectionTest.cpp::main()`。它只依赖真实 MySQL 和已建好的 `users` 表，不启动 GateServer、ChatServer、Redis 或 Qt。

首先从 `UUCHAT_MYSQL_PASSWORD` 取得应用密码，再创建 `MySqlConnection`。密码不作为命令行参数，也不打印到结果。构造成功之后，`auto& database = connection.native()` 取得仍由连接对象拥有的引用。

接着准备账号名、空邮箱、16 字节盐、32 字节派生值和迭代次数。测试材料特意包含 `0x00` 与 `0xff`，使查询核对能够发现把二进制误当普通文本的错误。调用 `START TRANSACTION` 后，后续插入处于这条连接的同一个事务里。

关键的两步是：

```cpp
const auto insert = database.prepare_statement(
    "INSERT INTO users "
    "(username, email, password_salt, password_digest, password_iterations) "
    "VALUES (?, ?, ?, ?, ?)");
database.execute(insert.bind(username, email, salt, digest, iterations), result);
const auto id = result.last_insert_id();
```

`prepare_statement()` 把带占位符的 SQL 结构发给服务器，返回该连接内的语句句柄；它还没有插入行。`bind()` 把句柄与 5 个具体参数组织成可执行请求，`execute()` 才发送参数并执行。账号、邮箱和二进制字段都作为数据传递，没有拼接进 SQL 语法。同步调用返回时参数已发送完成；这与异步发送需要保留输入直到完成回调的生命周期不同。

`results` 在插入后保存影响行数、自增 ID 等响应信息。代码立即取出 `last_insert_id()`，因为下一次 `execute()` 会覆盖同一个 `result`。随后用另一个带 `WHERE id = ?` 的预处理语句查询刚写入的记录，检查身份、账号、邮箱、两段二进制和迭代次数是否全部一致。这里使用同一条连接，所以事务能够读到自己尚未提交的插入；真正注册时还要让写入提交。

`results` 拥有返回数据；`row_view` 和 `blob_view` 只是对它的视图。代码在复用 `result` 之前完成字段核对，不把这些视图保存到连接之外。如果以后要把查询结果交给业务对象，应把需要的字段复制到该对象拥有的字符串、数组或其他值类型中。

最后执行 `ROLLBACK`，再按相同 ID 查询，确认测试行已经消失，然后关闭连接。服务器会在关闭连接时释放这两条预处理语句；语句句柄自身析构不代表发送了关闭语句的命令。若中途抛出异常，连接析构关闭传输，InnoDB 会在检测到断连后回滚未提交事务。入口只在最外层捕获数据库诊断异常或其他异常，打印原因并返回失败，不在连接和每次 SQL 调用周围重复捕获。

这次回滚是验证程序清理测试数据的选择。后续真实注册必须保留写入结果，不能直接照搬验证程序的回滚流程。

## 6. 构建与本地开发实例

独立 CMake 工程位于 `server/common/mysql/`。`UuchatMysql` 是可复用静态库，`MySqlConnectionTest` 只在独立配置该目录时创建；两个现有服务尚未链接它，因此启动条件没有变化。

依赖使用 vcpkg 的 `x64-windows` 构建，CMake 通过 `Boost::mysql` 传递 Boost.Charconv、OpenSSL 等依赖。这里使用 vcpkg 工具链处理包查找及运行时 DLL 复制，不使用本机 Boost 目录中已有的 MinGW `.a` 文件。

在项目根目录用 PowerShell 执行：

```powershell
# 首次准备依赖；已经安装后无需每次重跑。
D:/cppsoft/vcpkg/vcpkg.exe install boost-mysql:x64-windows

cmake -S server/common/mysql -B .work/build/MySql-msvc `
  -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE=D:/cppsoft/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build .work/build/MySql-msvc --config Release --target MySqlConnectionTest --parallel 4
```

本机开发实例使用官方 Windows ZIP 版 MySQL 8.4.7，文件位于 `.work/deps/mysql-8.4.7-winx64/`；配置、数据和本地凭据位于 `.work/mysql-dev/`。它仅监听 `127.0.0.1:3306`，关闭 MySQL X Protocol，不注册为 Windows 服务，也不设置开机自启。所有这些文件均被现有 `.work/` 忽略规则排除。

已配置好的本机实例可按以下方式启动；已经运行时不重复启动：

```powershell
$project = (Get-Location).Path.Replace('\', '/')
$mysql = "$project/.work/deps/mysql-8.4.7-winx64/bin"
Start-Process -FilePath "$mysql/mysqld.exe" `
  -ArgumentList "--defaults-file=$project/.work/mysql-dev/my.ini" `
  -WindowStyle Hidden

# 只在当前 PowerShell 进程中加载应用密码，不输出凭据内容。
$credentials = Get-Content .work/mysql-dev/credentials.json | ConvertFrom-Json
$env:UUCHAT_MYSQL_PASSWORD = $credentials.app_password
& ./.work/build/MySql-msvc/Release/MySqlConnectionTest.exe
Remove-Item Env:UUCHAT_MYSQL_PASSWORD
```

需要查询数据库时，使用本机已生成的管理员配置；该文件只保留在 `.work`：

```powershell
& "$mysql/mysql.exe" "--defaults-extra-file=$project/.work/mysql-dev/admin.cnf" uuchat
```

停止本单元的独立实例使用正常 shutdown，让服务器完成退出：

```powershell
& "$mysql/mysqladmin.exe" "--defaults-extra-file=$project/.work/mysql-dev/admin.cnf" shutdown
```

换一台机器需要先准备同样的 MySQL ZIP、初始化新的数据目录、设置管理员和应用密码，再以管理员执行 `server/common/mysql/schema/001_users.sql`，最后给应用账号授予上述业务表读写权限。不要复制本机密码，也不要把 `--initialize-insecure` 当成日常启动参数对已有数据目录重复执行。连接对象本身不负责建库、建账号或变更表结构。

## 7. 本单元的验证与边界

本机使用 Visual Studio 18 2026 生成器，以 MSVC x64 / Release 构建 `UuchatMysql` 和 `MySqlConnectionTest` 成功；依赖为 Boost.MySQL / Boost.Charconv 1.91.0、OpenSSL 3.6.2。程序连接真实 MySQL 8.4.7，完成预处理插入与查询，核对账号、空邮箱、包含 `0x00` / `0xff` 的 16 / 32 字节二进制材料及迭代次数；测试 ID 为 `10001`，回滚后查询为空，程序退出码为 `0`。验证没有向表中留下测试账号。

本单元完成后，账号仍在 GateServer 内存中；数据库中的用户表不等于注册接口已经持久化。账号迁移时还要让数据库分配用户 ID、处理重复账号、恢复密码材料，并重新审视 GateServer 启动轮换 Redis 账号 epoch 的行为。消息表、离线消息与客户端聊天页面继续按后续教学单元推进。

本单元本机验证通过，停在这里等待用户阅读与验收。

MySQL 基础概念和验证程序的逐步源码讲解见[入门补充文档](unit-06-mysql-beginner-walkthrough.md)。
