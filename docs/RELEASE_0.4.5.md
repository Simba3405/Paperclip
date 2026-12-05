# Paperclip v0.4.5 (Windows x64)

- Desktop runs no longer impose a default 24,000-token cumulative planning budget. Explicitly configured budgets still apply.
- Suspected stalls trigger a separate progress-review request based on the goal and recent tool outcomes. The reviewer has no tools: `STOP` ends the run; `CONTINUE` or an invalid or unavailable verdict lets it proceed.
- Configure the `review` route to use a separate text model. If unset, the chat route is used for the review request. A cloud reviewer receives the goal and recent outcome excerpts.
- Manual cancellation and desktop-input and capture protections remain in effect.

The standard distribution does not include model weights or private API keys.
