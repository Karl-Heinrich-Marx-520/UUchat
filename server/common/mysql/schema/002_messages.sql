USE uuchat;

-- 一条消息使用稳定的用户 ID 关联双方；接收方索引供后续离线读取使用。
CREATE TABLE IF NOT EXISTS messages (
    id BIGINT NOT NULL AUTO_INCREMENT,
    sender_id BIGINT NOT NULL,
    recipient_id BIGINT NOT NULL,
    body TEXT NOT NULL,
    request_id CHAR(36) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    created_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    PRIMARY KEY (id),
    UNIQUE KEY uq_messages_sender_request (sender_id, request_id),
    KEY ix_messages_recipient_id_id (recipient_id, id),
    KEY ix_messages_sender_id_id (sender_id, id),
    CONSTRAINT fk_messages_sender
        FOREIGN KEY (sender_id) REFERENCES users (id),
    CONSTRAINT fk_messages_recipient
        FOREIGN KEY (recipient_id) REFERENCES users (id)
) ENGINE = InnoDB
    DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_bin;
