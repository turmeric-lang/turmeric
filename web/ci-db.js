// The /ci store's D1 database (docs/archive/ci-metrics-d1-plan.md).
//
// cloudflare.config.ts binds it as CI_DB, and tests/ci-d1-setup.mjs migrates a
// local copy for the Playwright run. `cf d1 migrations apply` takes the ID, not
// the name, so the `migrate-ci-db` script in package.json spells it out too --
// JSON cannot import it. Change all three together.
export const CI_DB_NAME = 'ci-metrics';
export const CI_DB_ID = 'b25ff4cf-0e0c-4233-b79a-b15147fa4a6e';
