-- mod-tofubots-adjustments: one-way shares, accounts that let another account bring all their characters along as bots (src/BotFamily.cpp).
-- Schema: acore_characters. Applied by the worldserver updater as module SQL (state MODULE). Re-runnable: creates the table only when it is missing.
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofubots_share'; returns one row.
-- Revert: revert/revert_tofubots_adjustments_03_shares.sql (outside data/sql so the updater never applies it).
CREATE TABLE IF NOT EXISTS `tofubots_share` (
    `owner` INT UNSIGNED NOT NULL COMMENT 'account.id whose characters are shared',
    `user` INT UNSIGNED NOT NULL COMMENT 'account.id that may use them',
    `since` INT UNSIGNED NOT NULL COMMENT 'Unix time',
    PRIMARY KEY (`owner`, `user`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofubots-adjustments: one-way shares between accounts';
