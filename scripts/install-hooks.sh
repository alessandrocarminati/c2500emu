#!/bin/sh
# Use the repository's hooks (scripts/hooks), which include the pre-push
# check that keeps Cisco images off public remotes. Run once per clone.
cd "$(git rev-parse --show-toplevel)" || exit 1
git config core.hooksPath scripts/hooks
echo "hooks installed: core.hooksPath = scripts/hooks"
for r in $(git remote); do
    url=$(git remote get-url "$r")
    pub=$(git config --type=bool --get "remote.$r.public" 2>/dev/null)
    if [ -z "$pub" ]; then
        case $url in
        *github.com*|*gitlab.com*|*bitbucket.org*|*codeberg.org*) pub="true (by URL)" ;;
        *) pub="false (by URL)" ;;
        esac
    fi
    echo "  remote $r: public=$pub  $url"
done
echo "Mark another remote public with: git config remote.<name>.public true"
