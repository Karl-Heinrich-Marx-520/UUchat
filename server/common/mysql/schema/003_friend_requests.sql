USE uuchat;

-- 每个有向用户对保留一条当前申请；重复提交复用它，不把点击次数作为申请历史。
CREATE TABLE IF NOT EXISTS friend_requests (
    id BIGINT NOT NULL AUTO_INCREMENT,
    requester_id BIGINT NOT NULL,
    recipient_id BIGINT NOT NULL,
    greeting VARCHAR(256) NOT NULL,
    status VARCHAR(16) NOT NULL DEFAULT 'pending',
    created_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    PRIMARY KEY (id),
    UNIQUE KEY uq_friend_requests_pair (requester_id, recipient_id),
    KEY ix_friend_requests_recipient_id_id (recipient_id, id),
    CONSTRAINT fk_friend_requests_requester
        FOREIGN KEY (requester_id) REFERENCES users (id),
    CONSTRAINT fk_friend_requests_recipient
        FOREIGN KEY (recipient_id) REFERENCES users (id),
    CONSTRAINT ck_friend_requests_distinct_users CHECK (requester_id <> recipient_id),
    CONSTRAINT ck_friend_requests_status CHECK (status IN ('pending', 'accepted', 'rejected'))
) ENGINE = InnoDB
    DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin;
