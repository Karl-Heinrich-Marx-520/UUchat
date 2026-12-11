#ifndef GLOBAL_H
#define GLOBAL_H

enum ReqId{
    ID_GET_VARIFY_CODE = 1001,     // 获取验证码
    ID_REG_USER = 1002,            // 注册用户
    ID_LOGIN_USER = 1003,          // HTTP 登录；与 TCP 消息编号分别维护
};


enum Modules{
    REGISTERMOD = 0,
    LOGINMOD = 1,
};


enum ErrorCodes{
    SUCCESS = 0,
    ERR_JSON = 1,
    ERR_NETWORK = 2,
};

#endif // GLOBAL_H
