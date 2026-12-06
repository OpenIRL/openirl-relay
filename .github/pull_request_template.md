## Summary

<!-- What changes and why. -->

## Related issues

<!-- For example: Fixes #123 -->

## Testing

<!-- Tests added or changed, and how you ran them. Encoder, player and protocols, if relevant. -->

## Checklist

- [ ] Commits follow Conventional Commits
- [ ] Tests cover the change, including error paths
- [ ] `ctest` passes; threading changes also pass under `RELAY_SANITIZE=thread`
- [ ] Streaming changes pass the end-to-end smoke test (`scripts/e2e-srt.sh`)
- [ ] No stream keys, API keys or license credentials in new logs, errors or public responses
- [ ] Documentation updated where behaviour or configuration changed
- [ ] `CHANGELOG.md` updated under `Unreleased` for user-facing changes
