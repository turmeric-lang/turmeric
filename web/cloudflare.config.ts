// The Try Turmeric Worker: turmeric-lang.com, served by worker.js and the
// static bundle Vite builds.
//
// This replaced wrangler.jsonc when @cloudflare/vite-plugin went to 2.x, which
// reads only this file (a wrangler.jsonc beside it is an error). `vite build`
// writes the Worker, its assets and what this declares into the Build Output
// under .cloudflare/output/, and `cf deploy --prebuilt` uploads that -- see the
// `deploy` script in package.json. Wrangler refuses to deploy Build Output.
import { bindings, defineConfig } from "cf/config";
import * as entrypoint from "./worker.js" with { type: "cf-worker" };
import { CI_DB_ID, CI_DB_NAME } from "./ci-db.js";

export default defineConfig({
  worker: {
    name: "try-turmeric",
    compatibilityDate: "2026-05-14",
    compatibilityFlags: ["nodejs_compat"],
    entrypoint,
    observability: { enabled: true },
    domains: ["turmeric-lang.com", "www.turmeric-lang.com"],
    env: {
      // The static bundle; worker.js hands it every request it does not answer.
      ASSETS: bindings.assets(),
      // The store behind /ci (ci-api.js, docs/archive/ci-metrics-d1-plan.md).
      // Schema: migrations/, applied by `npm run migrate-ci-db`.
      CI_DB: bindings.d1({ name: CI_DB_NAME, id: CI_DB_ID }),
      // The bearer token CI reports with. Its value is never in the tree: set
      // it with `cf workers secrets update`; locally it comes from
      // web/.dev.vars, and in the Playwright run from vite.config.js.
      CI_METRICS_TOKEN: bindings.secret(),
    },
  },
});
