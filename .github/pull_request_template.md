## What and why

<!-- What does this change, and why? Link the issue: "Fixes #123". -->

## How it was tested

<!-- The tests you added or ran: ctest, test_e2e scenarios, ci/*.sh, manual steps. -->

## Checklist

- [ ] `ctest --output-on-failure` passes, and new behaviour has a test
- [ ] No new compiler warnings
- [ ] Docs updated (`docs/`, and `website/sidebars.js` for new pages); `npm run build` passes
- [ ] Config changes are in the JSON Schema and the configuration reference
- [ ] API changes are in `server/schema/openapi.json` and `docs/rest-api.md`
- [ ] User-visible changes are listed under *Unreleased* in `CHANGELOG.md`
