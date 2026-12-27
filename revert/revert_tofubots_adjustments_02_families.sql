-- Revert of data/sql/db-characters/tofubots_adjustments_02_families.sql. Schema: acore_characters.
-- Run only after the module is removed from the build (else the updater creates the tables again at the next start). Every family is lost.
DROP TABLE IF EXISTS `tofubots_family_block`;
DROP TABLE IF EXISTS `tofubots_family_request`;
DROP TABLE IF EXISTS `tofubots_family_member`;
DROP TABLE IF EXISTS `tofubots_family`;
