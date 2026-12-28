-- Revert of data/sql/db-characters/tofubots_adjustments_03_shares.sql. Schema: acore_characters.
-- Run only after the module is removed from the build (else the updater creates the table again at the next start). All account sharing is lost.
DROP TABLE IF EXISTS `tofubots_account_share`;
