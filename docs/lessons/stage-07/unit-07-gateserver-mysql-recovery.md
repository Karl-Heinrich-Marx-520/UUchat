# 阶段七单元 7：GateServer 的 MySQL 断线恢复

单元 6 已由用户授权进入下一单元。本单元解决 GateServer 运行期间 MySQL 连接失效后，数据库恢复了但注册、登录仍无法继续使用的问题。当前失败请求返回原有的 HTTP 503；后续账号请求触发连接和预处理语句重建，不自动重放失败请求。

## 1. 原来的对象关系和问题

GateServer 的 `Server` 持有 `LogicSystem`，`LogicSystem` 持有 `UserStore`，`UserStore` 又拥有一条 `MySqlConnection` 和注册、查找各一条预处理语句。HTTP 请求在 GateServer 唯一的 I/O 线程依次执行：`HttpConnection::handle_request()` 调用 `LogicSystem::handle_post()`，路由处理器校验输入，注册调用 `UserStore::register_user()`，登录通过 `authenticate()` 调用 `find_user()`。

连接和语句原来只在 UserStore 构造时创建。运行期间 SQL 出错会向上抛给 `handle_post()`，在那里转成 503，但连接断开后，后续请求仍使用原连接和原语句，因此无法自行恢复。预处理语句属于创建它的 MySQL 会话，重连得到新的会话后不能继续使用旧句柄。

本单元不改变对象所有权、线程数量、HTTP 协议和表结构。单元 5 已在公共 `MySqlConnection` 中保存连接配置并提供 `reconnect()`，GateServer 复用该能力；恢复状态放在拥有连接和语句的 `UserStore`，HTTP 层继续负责把 SQL 异常转换为响应。

## 2. 先让 UserStore 能重新准备语句

在 `server/GateServer/include/UserStore.h`，`database_ready_` 的初值为 `true`，因为构造函数成功返回就意味着连接和语句都已就绪。新增的 `prepare_statements()` 管理两条语句，`ensure_ready()` 在必要时恢复；`note_storage_error()` 供 HTTP 边界反馈 SQL 错误。三者与连接一起由同一个 UserStore 持有，仍只在 GateServer 单个 I/O 线程访问，无需额外加锁。

在 `UserStore.cpp`，构造函数先构造 `connection_`，再调用 `prepare_statements()`；后者把原构造函数初始化列表中的 INSERT 和 SELECT 原样移入函数，分别写入 `insert_user_` 和 `select_user_`。两条语句仍在启动时准备，但现在重连后可以调用同一个函数创建属于新会话的句柄。

`ensure_ready()` 检查 `database_ready_`：就绪时直接返回；未就绪时先调用 `connection_.reconnect()`，然后重新准备两条语句，全部成功后才把状态改为 `true`。如果连接或准备任一步抛异常，赋值不会执行，状态保持未就绪，后续请求仍会尝试恢复；不会拿只准备了一部分的语句处理业务。

## 3. 在真正访问账号存储时恢复

`register_user()` 开头先调用 `ensure_ready()`，然后才派生密码和执行 INSERT；`find_user()` 开头也调用它，随后执行 SELECT。登录通过 `authenticate()` 调用 `find_user()`，因此无需再写一套恢复逻辑；直接使用 `find_user()` 的其他调用方同样能触发恢复。HTTP 输入校验不通过时不会访问存储，也不会启动重连。

一次请求只执行一次业务：如果 INSERT 执行期间连接断开，异常直接向上返回，当前注册不会在重连后自动再次执行。数据库可能已经提交但确认丢失，客户端收到 503 时不能断言账号一定没有创建；用户可在服务恢复后尝试登录，或再次注册并根据用户名已存在的结果判断。

## 4. 区分连接失效与普通错误

`LogicSystem::handle_post()` 原本在路由执行边界捕获 `boost::system::system_error` 并返回 503；现在对于 `/register` 和 `/login`，它先把错误码传给 `users_.note_storage_error()`。`handle_post()` 因此需要修改 UserStore，声明与定义均去掉 `const`；`HttpConnection` 仍以原方式调用它。

`note_storage_error()` 使用 `boost::mysql::is_fatal_error()` 判断连接或协议错误是否使会话不可继续使用；致命错误设置 `database_ready_ = false`，普通 SQL 错误不改变就绪状态。处理重复用户名的代码仍在 `register_user()` 内将明确的唯一键冲突转换为业务空值，路由返回 409，不经过连接失效标记。非账号路由也不会因为这个新增步骤标记 UserStore。

执行顺序可以概括为：原连接发生致命错误 → 本次账号请求返回 503 并标记未就绪 → 后续有效账号请求进入 `ensure_ready()` → 重新连接并准备两条语句 → 执行本次新请求。重连本身失败时仍返回 503，保持未就绪，等待再一次请求。

## 5. 验证与边界

MSVC Release GateServer 构建通过。真实 MySQL 联调中，主动断开 GateServer 的连接后，首次登录返回 503，后续登录触发新连接并成功，注册也恢复；重复注册返回 409 且连接未替换。停止开发数据库后，请求与后续重连返回 503；数据库重新启动后，无需重启 GateServer 即可登录。临时账号、Token 与测试进程已清理，原服务状态已恢复。

本轮没有在 INSERT 提交前后故意中断连接验证结果未知窗口；不自动重放由代码路径保证。启动时数据库不可用仍会导致启动失败。同步 SQL 和重连占用唯一 I/O 线程，没有后台重连、应用层连接超时、注册幂等或 Redis 故障恢复。
