-- mod-tofubots-adjustments: account sharing, pairs of accounts that may bring all of each other's characters along as bots (src/BotFamily.cpp).
-- Schema: acore_characters. Applied by the worldserver updater as module SQL (state MODULE). Re-runnable: creates the table only when it is missing.
-- Drops tofubots_share, one-way shares, which nothing reads: the side that gave its characters never got the other's, so they are not turned into pairs. Open requests for one (family 0) go too, because a yes now opens both accounts. Any later edit of this file runs that DELETE again.
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofubots_%share'; returns one row, tofubots_account_share.
-- Revert: revert/revert_tofubots_adjustments_03_shares.sql (outside data/sql so the updater never applies it).
DROP TABLE IF EXISTS `tofubots_share`;
DELETE FROM `tofubots_family_request` WHERE `family` = 0;
CREATE TABLE IF NOT EXISTS `tofubots_account_share` (
    `low` INT UNSIGNED NOT NULL COMMENT 'account.id, the lower of the two',
    `high` INT UNSIGNED NOT NULL COMMENT 'account.id, the higher of the two',
    `since` INT UNSIGNED NOT NULL COMMENT 'Unix time',
    PRIMARY KEY (`low`, `high`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='mod-tofubots-adjustments: accounts that share their characters with each other';
