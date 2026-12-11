USE uuchat;

-- 双方共享一行好友关系；固定 ID 顺序使 A-B 与 B-A 使用同一个主键。
CREATE TABLE IF NOT EXISTS friendships (
    user_low_id BIGINT NOT NULL,
    user_high_id BIGINT NOT NULL,
    created_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    PRIMARY KEY (user_low_id, user_high_id),
    KEY ix_friendships_high (user_high_id),
    CONSTRAINT fk_friendships_low FOREIGN KEY (user_low_id) REFERENCES users (id),
    CONSTRAINT fk_friendships_high FOREIGN KEY (user_high_id) REFERENCES users (id),
    CONSTRAINT ck_friendships_order CHECK (user_low_id < user_high_id)
) ENGINE = InnoDB
    DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin;
