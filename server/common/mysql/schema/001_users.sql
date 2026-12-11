-- 由管理员首次建库；应用账号只需要业务表的读写权限。
CREATE DATABASE IF NOT EXISTS uuchat
    CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin;
USE uuchat;

-- 对应现有 UserRecord；用户名区分大小写，邮箱可为空字符串但不要求唯一。
-- 盐和派生值按原始字节保存，不存明文密码，也不转成十六进制字符串。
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
