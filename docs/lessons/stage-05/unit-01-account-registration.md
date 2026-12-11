# 单元 1：最小账号密码注册

日期：2026 年 11 月 6 日。分支：`stage/05-chat-mvp`，基于阶段四已验收的 main 提交 `c2989fa` 更新。

## 这个单元解决什么问题

阶段四的 ChatServer 只认识固定开发凭据 `10001 / uuchat-dev-token-10001`，还没有真实账号来源。本单元先让客户端可以创建自己的账号，得到用户 ID；下一单元才能讨论如何用该账号的密码登录。

修改前的实际情况是：Qt 注册确定按钮只显示“注册逻辑待接入”；GateServer 没有注册 HTTP 路由；`user.proto` 虽然已有注册消息和 RPC 声明，却没有注册服务实现。旧版本在临时端口 `63330` 上收到 `POST /register` 后，实际返回 HTTP `404`、业务码 `1003`。

本单元的可验证目标是：只启动 GateServer，客户端提交账号和密码就能注册；同一进程内重复账号被拒绝；邮箱选填，验证码服务不参与；账号表保存随机盐和密码派生值。完成后停止，等待用户验收。

注册成功只说明账号记录已创建，不表示已经登录。当前没有登录接口和 Token 签发，ChatServer 的开发凭据也没有改变。即使新账号恰好获得 ID `10001`，也不代表它的密码已经和 ChatServer 的固定 Token 连通。

## 1. 范围与设计选择

### 1.1 账号表先放在哪里

新增 `UserStore`，由 GateServer 的 `LogicSystem` 直接拥有，以 `unordered_map<string, UserRecord>` 保存当前进程的账号。账号名是键，记录包含用户 ID、账号名、可选邮箱和密码派生结果。

这一步先建立注册业务，不提前加入 MySQL 连接池、用户微服务或新的注册 RPC 调用。现有 `UserService.Register` 仍只是可生成和编译的契约，HTTP 注册实际直接调用进程内 `UserStore`。

账号表随 GateServer 启动创建，随进程结束销毁。当前没有保存到文件、Redis 或 MySQL，重启后账号消失，ID 又从 `10001` 开始。这是本单元明确的内存实现边界，不是已经完成持久化。

### 1.2 本单元使用的字段规则

| 字段 | 规则 |
|---|---|
| `username` | 必填字符串，3 至 32 个 ASCII 英文字母、数字或下划线，区分大小写 |
| `password` | 必填字符串，按 UTF-8 字节计长，8 至 128 字节，不修剪、不截断 |
| `email` | 可省略或传空字符串；非空时不超过 254 字节，并沿用网关现有最小邮箱格式检查 |
| 确认密码 | Qt 本地比较，不发送给服务端 |
| 验证码 | 不作为注册字段，不调用生成或校验接口 |

Qt 对账号和邮箱执行 `trimmed()`，服务端按实际收到的账号字符串检查，不自动修改大小写或去空格。`Alice` 和 `alice` 当前是不同账号。邮箱不作为唯一键，也不验证其归属。

### 1.3 密码为什么不能直接存

注册要为后续密码校验留下依据，因此账号表需要保存密码的派生结果。当前选择 PBKDF2-HMAC-SHA256，使用 16 字节系统随机盐、600,000 次迭代和 32 字节输出：

```text
本次提交的密码 + 当前账号的随机盐 + 迭代次数
                       ↓ PBKDF2-HMAC-SHA256
                   32 字节派生值
```

盐让相同密码的两个账号得到不同结果；迭代次数增加每次候选密码计算的成本。盐不需要保密，但要和派生值一起保存，后续登录才能用提交的密码与原盐重新计算。本单元保存参数，尚未实现登录时的比较。

实现使用 Windows 自带 CNG API，链接项目原本已经使用的 `bcrypt.lib`，不自行实现密码算法。这里的 bcrypt 库名指 Windows CNG 系统库，当前算法仍是 PBKDF2，不是同名的 bcrypt 密码哈希算法。当前选择减少了新增依赖，但调用本身属于 Windows API，后续 Linux 部署需要替换密码派生后端。

明文密码在 HTTP 请求和解析结果的处理期间仍存在内存里；本单元保证不把它写进账号记录、日志或响应，没有实现所有临时内存的清零。密码派生也不加密 HTTP 传输，当前运行验收使用本机回环地址。

## 2. 对象关系与完整路径

```text
Qt RegisterDialog
  → Httpmgr 发送 POST /register
  → GateServer HttpConnection 读取完整 HTTP 请求
  → LogicSystem 查找 POST 路由
  → handle_register 校验 JSON 和字段
  → UserStore 检查账号、派生密码、插入记录
  → handle_register 设置 JSON 响应
  → HttpConnection 异步写回并关闭 HTTP 连接
  → Qt 解释成功或失败结果
```

Server 已经拥有 `LogicSystem`，现在 `LogicSystem` 又按值拥有 `UserStore users_`，因此多个 HTTP 连接共享同一份账号表；不是每条连接临时建一份。账号表不拥有 socket，也不保存 `HttpConnection` 引用。

GateServer 当前只有主线程调用一个 `io_context.run()`，注册处理同步执行，没有把密码派生投到其他线程。因此重复判断与插入之间不会被另一个注册处理穿插，不加 mutex。如果以后增加网关 I/O 线程或把账号任务投到线程池，需要重新确定账号表的串行边界，不能直接沿用这个无锁假设。

## 3. 顺着实际代码阅读

### 3.1 LogicSystem.h：账号表跟随业务对象存活

头文件新增 `#include "UserStore.h"`、注册处理函数声明，以及：

```cpp
UserStore users_;
```

成员对象直接表达所有权，不需要单例、裸指针或额外 shared_ptr。构造 `LogicSystem` 时账号表默认构造为空，`next_user_id_` 初始化为 `10001`。验证码客户端继续保留给原接口使用。

### 3.2 register_handlers：让 HTTP 路由找到处理函数

`LogicSystem.cpp::register_handlers()` 增加：

```cpp
post_handlers_.emplace("/register", [this](HttpConnection& connection) {
    handle_register(connection);
});
```

已有 `HttpConnection::handle_request()` 根据 POST 方法查找路由表，不需要为注册再增加 HTTP 会话类。lambda 借用所属 `LogicSystem`，生命周期遵循原先 Server/HTTP 会话的关系。

### 3.3 handle_register：先检查，再创建，最后回应

函数按 4 个步骤组织。

第一步解析 `connection.request().body()`。只有 JSON 解析异常在这里转换为 HTTP `400 / 1001`，然后单独检查对象、必要字段和类型。缺少账号密码、类型错误或非字符串邮箱返回 `400 / 1007`，不访问账号表。

第二步取出账号、密码引用和可选邮箱，检查账号字符范围与长度、密码字节长度；非空邮箱沿用 `is_valid_email()`。这里不是信任 Qt 的校验，手工 HTTP 请求同样经过这个服务端边界。所有必要输入通过后才进入密码派生。

第三步调用：

```cpp
const auto id = users_.register_user(username, password, email);
```

输入数据在同步调用期间有效即可。重复账号返回空的 `optional`，路由将它映射成 HTTP `409 / 1008`。其他情况返回创建后的用户 ID。注册路由没有调用 `varify_client_`，也没有调用 gRPC UserService。

第四步以 HTTP `201 Created` 返回：

```json
{"error":0,"msg":"registered","user_id":10001,"username":"alice"}
```

只包含公开身份字段，不回传密码、盐、派生值或 Token。设置响应后，原有 `HttpConnection` 继续异步写响应和关闭连接。

### 3.4 UserStore.h：记录保存什么

`PasswordHash` 保存两个固定长度数组和迭代次数：

```cpp
struct PasswordHash {
    std::array<unsigned char, 16> salt;
    std::array<unsigned char, 32> digest;
    std::uint64_t iterations = 600000;
};
```

`UserRecord` 保存 `id`、`username`、`email` 和 `password_hash`，没有明文密码成员。算法当前由代码固定为 PBKDF2-HMAC-SHA256，尚未引入多算法迁移格式。

账号表的键保证账号唯一，整数 ID 标识用户；它不同于 ChatServer 的 UUID 连接标识。`find_user()` 返回表内记录的只读指针，本轮用于独立检查实际保存的盐和派生值；没有通过 HTTP 暴露该记录，也没有实现登录逻辑。

### 3.5 register_user：重复检查先于密码派生

`UserStore.cpp::register_user()` 首先执行：

```cpp
if (users_.contains(username)) {
    return std::nullopt;
}
```

重复账号直接结束，不覆盖旧记录，也不浪费一次密码派生。随后调用 `hash_password(password)`，拿到独立盐和派生值后才组装记录：

```cpp
const auto id = next_user_id_;
UserRecord record{id, username, std::move(email), std::move(password_hash)};
users_.emplace(std::move(username), std::move(record));
++next_user_id_;
return id;
```

记录里保留一份账号名，哈希表键再拥有一份账号名；邮箱和派生结果转移到记录。成功插入后才递增 ID，所以输入拒绝、重复账号或派生失败不消耗正常创建所需的 ID。

### 3.6 hash_password：把复杂算法交给系统库

这个文件内函数先构造 `PasswordHash result{}`，用 `BCryptGenRandom()` 和 `BCRYPT_USE_SYSTEM_PREFERRED_RNG` 填充 16 字节盐。随机源失败就抛出异常，交给当前 main 的终止边界报告，不生成假盐继续注册。

然后用 `BCryptOpenAlgorithmProvider()` 打开 `BCRYPT_SHA256_ALGORITHM`，并传入 `BCRYPT_ALG_HANDLE_HMAC_FLAG`。这表示给 PBKDF2 提供 HMAC-SHA256，不能仅打开一个普通摘要算法就认为输入完全相同。

句柄由带自定义删除器的 `unique_ptr<void, ...>` 接管；删除器调用 `BCryptCloseAlgorithmProvider()`。函数正常返回或后面的派生步骤抛异常，都能释放该句柄，不增加手工关闭分支。

最后调用 `BCryptDeriveKeyPBKDF2()`，按顺序传入算法句柄、密码指针与字节数、盐及长度、迭代次数、输出数组及长度、标志 `0`。CNG 的密码参数使用非 const 指针，代码做类型适配；该输入在本次调用中仅供读取。调用成功后返回整个 `PasswordHash`，账号表接收结果，不长期借用密码字符串。

必要的 3 个 CNG 失败判断对应随机源、算法提供程序和派生调用。当前失败直接结束 GateServer，没有增加逐层 catch、自动重试或复杂错误体系。

### 3.7 Qt：从表单走到实际网络请求

`registerdialog.ui` 删除验证码输入和获取按钮，窗口缩小到适合 4 行输入的高度；邮箱占位文字明确选填。`registerdialog.h/.cpp` 删除验证码倒计时和旧回包路由表，保留注册这一条路径。

点击确定后，`on_btnOk_clicked()` 读取账号、密码和确认密码，检查账号格式和密码字节长度，再比较两次密码。成功后构造 `username/password` JSON，邮箱非空才加入，禁用按钮并设置“注册中...”，调用已有 `Httpmgr::PostHttpReq()`。

网络响应仍由原 `Httpmgr` 分发。它原本就会保留 HTTP `400/409` 的 JSON 响应体，因此本单元不用改 HTTP 管理器。注册槽只接收 `ID_REG_USER`，恢复按钮后处理网络错误、JSON 格式错误和业务错误；重复账号显示明确提示。

成功时清空两个密码输入框，弹出用户 ID 提示，发出 `backToLogin()`。现有 LoginDialog 收到信号后隐藏注册窗口、恢复登录窗口。登录按钮本身仍是待接入状态，没有因本次注册而变成真实登录。

### 3.8 构建和旧 proto 契约

GateServer 的 CMake 加入 UserStore 源文件，明确拒绝非 MSVC 服务器构建，并定义 `NOMINMAX`，防止 Windows 头文件宏污染标准库调用。已有系统链接项含 `bcrypt`，因此直接复用，不增加第三方密码库。

`user.proto` 保留现有字段编号 `1/2/3`，删除验证码字段后写成：

```proto
reserved 4;
reserved "verification_code";
```

保留废弃编号和名称，避免未来把旧编号复用于不同含义。邮箱继续使用字段 `2`；是否必填属于业务规则。CMake 修改或 proto 变化会触发原有生成步骤，生成物仍保存在 `.work/generated/GateServer/`。

该契约仍会编译，但当前注册没有走它声明的 gRPC 服务。本单元没有为注册新增服务进程。

## 4. HTTP 契约和当前状态变化

| 结果 | HTTP | JSON error | 是否创建记录 |
|---|---|---|---|
| 合法注册 | `201` | `0` | 是，返回 user_id 和 username |
| 重复账号 | `409` | `1008` | 否，保留原记录 |
| 非法 JSON | `400` | `1001` | 否 |
| 必填字段、类型、账号或密码长度不符合规则 | `400` | `1007` | 否 |
| 非空邮箱格式不符合规则 | `400` | `1002` | 否 |

这些是 GateServer 的 HTTP 业务码，与 ChatServer 的 TCP 错误码分别维护，不能因为数字相同就混用含义。

新进程为空表时，注册 alice 得到 `10001`，重复 alice 返回 `409`，再注册 bob 得到 `10002`。当前唯一性只覆盖这一个 Gateway 进程；没有跨进程共享账号、事务或重启恢复。

## 5. 本机实际验证

服务器使用 MSVC `19.50.35730.0`、Visual Studio 18 2026 的现有构建目录；客户端使用现有 Qt 6.11.0 MinGW Kit，MinGW 仅用于 Qt。

构建命令：

```powershell
cmake --build .work/build/GateServer --config Release --parallel 4
$env:Path = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\6.11.0\mingw_64\bin;' + $env:Path
cmake --build .work/client-build --parallel 4
```

两者实际构建成功。GateServer 构建仍有 gRPC 第三方 `IdentityKeyCertPair` 弃用警告，不影响本次结果。构建中重新生成、编译了调整后的 user.proto，没有手工编辑生成文件。

HTTP 验证使用 `.work/stage05-unit01/verify.py --qt-probe`，最终临时端口 `62503`。核对 13 个 HTTP 响应，覆盖省略邮箱注册、重复账号、带邮箱注册、非法 JSON、字段类型、账号字符与长度、短密码、非法邮箱和空邮箱；成功账号依次得到 `10001/10002/10003`。前后健康检查通过，正常 Ctrl+C 退出码为 `0`。

同一 Gateway 下，临时 Qt 驱动编译并调用实际 RegisterDialog 和 Httpmgr，使用 offscreen 平台验证：验证码控件不存在、不填邮箱注册成功、密码输入清空、返回登录信号发出、再次注册同一账号显示重复错误、提交按钮恢复可用。它没有模拟 HTTP 回包，实际经过网关。还检查了生成的表单截图；offscreen 测试需显式加载微软雅黑，未改产品字体或用户系统设置。

密码存储另做一次直接检查：临时 MSVC 程序调用真实 UserStore，创建两个密码相同的开发账号并导出盐和派生值，Python `hashlib.pbkdf2_hmac` 独立计算得到一致结果；盐为 16 字节，输出为 32 字节，迭代数为 600,000，两份盐和输出均不同，重复账号未覆盖旧记录或消耗 ID。这项检查没有新增生产查询接口。

结果保存在 `.work/stage05-unit01/server.json`、`storage-result.json`、`qt-probe.out.log` 与 `register-form.png`，临时驱动、源资料和构建产物不提交。测试期间没有启动验证码服务，也没有发出验证码 RPC；没有停止或更改已有 Redis 服务。本轮未验证真实桌面的手工点击、重启持久化、登录、Token、压力或性能。

## 6. 如何重复运行

在项目根目录启动 Gateway：

```powershell
.work/build/GateServer/Release/GateServer.exe 8080
```

Qt 配置仍通过可执行文件旁的 `config.ini` 读取网关地址，默认 `localhost:8080`。启动 `.work/client-build/UUchat.exe`，进入注册页，填账号、密码和确认密码，邮箱留空即可；成功后返回登录页。再次注册同一账号应提示重复。当前登录按钮尚未实现网络校验。

也可以在另一个 PowerShell 窗口发送两个相同请求，观察 `201` 后 `409`：

```powershell
@'
import http.client
import json

body = json.dumps({"username": "demo_user", "password": "demo-pass-123"})
for _ in range(2):
    connection = http.client.HTTPConnection("127.0.0.1", 8080, timeout=5)
    connection.request("POST", "/register", body, {"Content-Type": "application/json"})
    response = connection.getresponse()
    print(response.status, response.read().decode("utf-8"))
    connection.close()
'@ | python -B -
```

该示例假设 demo_user 在当前 Gateway 进程里尚未注册；重启进程会清空账号表。演示无需启动 VarifyGrpcServer 或 ChatServer。

## 7. 当前取舍与验收时应能复述的内容

密码派生当前在 GateServer 的单个 I/O 线程内同步执行，派生期间其他网关回调需要等待。这个教学实现只证明注册能正确创建账号，没有证明并发响应能力；后续接入登录时应结合实际耗时决定如何移动计算和串行访问账号表。没有为这一单元额外搭建逻辑池或微服务。

账号只在内存中，密码后端仅支持 Windows；这些限制都没有被“已完成注册”隐藏。当前单元的结束点是创建账号，下一步的登录需要读取记录、用提交密码和原盐派生并比较，随后才讨论签发 Token。

阅读时优先复述这条主线：HTTP 路由拿到 JSON，服务端检查输入，账号表先查重复再生成随机盐和派生值，插入记录后递增 ID，响应只返回公开身份，Qt 根据结果恢复按钮或返回登录页。确认能解释它，再开始下一单元。

## 官方依据

- Microsoft Learn：`BCryptDeriveKeyPBKDF2`，参数与 HMAC 提供程序要求：<https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcryptderivekeypbkdf2>。
- Microsoft Learn：`BCryptGenRandom`，系统首选随机源的参数约定：<https://learn.microsoft.com/en-us/windows/win32/api/bcrypt/nf-bcrypt-bcryptgenrandom>。
- OWASP Password Storage Cheat Sheet，实际读取并核对的官方仓库原文：<https://github.com/OWASP/CheatSheetSeries/blob/master/cheatsheets/Password_Storage_Cheat_Sheet.md>，其中 PBKDF2-HMAC-SHA256 列出 600,000 次迭代。选择 CNG 是当前 Windows 实现取舍，不表示该算法是所有环境下唯一选择。
- Protocol Buffers proto3 指南，删除字段后的 reserved 规则：<https://protobuf.dev/programming-guides/proto3/>。
