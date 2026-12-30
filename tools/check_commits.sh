#!/bin/sh
# Every commit of the history is René Chenard's alone: no trailer or footer crediting an AI tool or agent
# (Co-authored-by: Copilot, Cursor, Claude...), no agent as author or committer. Run by CI on every push.
set -eu
ai='copilot|cursor|claude|anthropic|gemini|antigravity|agy|openai|codex|chatgpt|kimi|moonshot|grok|xai|devin|aider|codeium|windsurf|tabnine|\[bot\]|noreply@github|agent'
allowed='rene.chenard.1@ulaval.ca|rene.chenard@gmail.com'
status=0
for c in $(git rev-list HEAD); do
  if git log -1 --format=%B "$c" | grep -qiE "^[[:space:]]*(co-authored-by|generated-by|assisted-by|made-with):.*($ai)|^[[:space:]]*(🤖[[:space:]]*)?(generated|created|written|made) (with|by|using) .*($ai)"; then
    echo "check_commits: $c credits an AI tool in its message"; status=1
  fi
  for f in '%ae' '%ce'; do
    email=$(git log -1 --format="$f" "$c")
    if ! printf '%s' "$email" | grep -qxiE "$allowed"; then
      echo "check_commits: $c has author/committer <$email>"; status=1
    fi
  done
done
[ "$status" -eq 0 ] && echo "check_commits: $(git rev-list --count HEAD) commits clean"
exit "$status"
