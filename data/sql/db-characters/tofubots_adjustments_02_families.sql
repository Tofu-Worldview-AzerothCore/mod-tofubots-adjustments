-- mod-tofubots-adjustments: families, the accounts whose characters may be brought along as each other's bots (src/BotFamily.cpp).
-- Schema: acore_characters. Applied by the worldserver updater as module SQL (state MODULE). Re-runnable: creates each table only when it is missing.
-- An account can be in several families. The founder is the one account that asks others to join. A request with family 0 asks for a one-way share (tofubots_adjustments_03_shares.sql).
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofubots_family%'; returns four rows.
-- Revert: revert/revert_tofubots_adjustments_02_families.sql (outside data/sql so the updater never applies it).
CREATE TABLE IF NOT EXISTS `tofubots_family` (
    `id` INT UNSIGNED NOT NULL,
    `name` VARCHAR(32) NOT NULL,
    `founder` INT UNSIGNED NOT NULL COMMENT 'account.id',
    PRIMARY KEY (`id`),
    UNIQUE KEY `name` (`name`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofubots-adjustments: families of accounts';
CREATE TABLE IF NOT EXISTS `tofubots_family_member` (
    `family` INT UNSIGNED NOT NULL,
    `account` INT UNSIGNED NOT NULL COMMENT 'account.id',
    `face` INT UNSIGNED NOT NULL COMMENT 'characters.guid: the character this account joined with',
    `joined` INT UNSIGNED NOT NULL COMMENT 'Unix time',
    PRIMARY KEY (`family`, `account`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofubots-adjustments: accounts of each family';
CREATE TABLE IF NOT EXISTS `tofubots_family_request` (
    `from_account` INT UNSIGNED NOT NULL,
    `to_account` INT UNSIGNED NOT NULL,
    `from_guid` INT UNSIGNED NOT NULL,
    `to_guid` INT UNSIGNED NOT NULL COMMENT 'the character that was asked for',
    `family` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT '0: a one-way share',
    `created` INT UNSIGNED NOT NULL COMMENT 'Unix time of the request, or of the refusal',
    `declined` TINYINT UNSIGNED NOT NULL DEFAULT 0,
    PRIMARY KEY (`from_account`, `to_account`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofubots-adjustments: open and refused family requests';
CREATE TABLE IF NOT EXISTS `tofubots_family_block` (
    `account` INT UNSIGNED NOT NULL,
    `blocked` INT UNSIGNED NOT NULL COMMENT 'account.id whose requests never reach account',
    PRIMARY KEY (`account`, `blocked`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofubots-adjustments: blocked family requests';
