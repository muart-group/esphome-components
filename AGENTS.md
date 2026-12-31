# Guidance for AI agents

For AI coding agents, and anyone using one, contributing to this repository. This is a starting point; a fuller guide will follow. See [README.md](README.md) for what the component does and how it is organized.

Much of the protocol handling is in [itp-packet](https://github.com/muart-group/itp-packet). Read [its AGENTS.md](https://github.com/muart-group/itp-packet/blob/main/AGENTS.md) too, especially what a `SetResponse` means and which words to use.

The aim is a diff the maintainer can read once and understand: it does what was asked, in words the codebase already uses, and touches nothing else.

## Say when an AI agent helped

End the message of any commit an AI agent helped write with an `Assisted-by:` line naming the agent:

```
Assisted-by: Claude
```

Don't add a `Co-Authored-By:` line for an agent, even if your tool does so by default. The person making the commit is its author and is responsible for it.

## Change only what the task needs

Before committing, go through the diff hunk by hunk and ask: **if I revert this hunk, does the change still work?** If it does, revert it.

- Don't restructure, rename, reorder, reword or reformat code you happen to be near.
- Keep existing comments and TODOs unless your change makes them wrong.
- If you notice something else worth fixing, mention it in the PR instead of fixing it.

## Prefer the simple version

- Implement what was asked, then stop. Propose further safeguards in the PR, with the log or test that shows they are needed.
- Before adding state to guard against a problem, check whether moving existing code avoids it.
- Some repetition is fine if it keeps each case easy to read and change.

## Make the commit message cover the whole commit

Match each hunk of `git diff --staged` to the words that describe it. If a hunk has none, add them or take the hunk out. Always mention changes to:

- what is sent to the heat pump or the thermostat
- what is published to Home Assistant, or accepted in a user's config
- log messages

## Say what was tested

In the PR, say whether the change was compiled, simulated or run on a real unit. Don't imply it was tested on hardware if it wasn't.
