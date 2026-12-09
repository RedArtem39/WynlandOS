# WynlandOS defaults for fish (shipped by tools/stage_base.sh)
# PATH: the system's folders added when missing, never set outright -- a
# `set -gx PATH ...` here dropped what fish had put first (fish_user_paths:
# fish_add_path, Claude Code's installer), and `claude` was "unknown"
for d in /sbin /usr/sbin /usr/bin /usr/local/bin
    contains -- $d $PATH; or set -gx PATH $d $PATH
end
# ~/.local/bin (pip --user, npm's prefix, Claude Code): as Ubuntu's ~/.profile
test -d ~/.local/bin; and not contains -- ~/.local/bin $PATH; and set -gx PATH ~/.local/bin $PATH
# the user's own folders first
for d in $fish_user_paths[-1..1]
    contains -- $d $PATH; or set -gx PATH $d $PATH
end
set -q TERM; or set -gx TERM xterm-256color
set -q LANG; or set -gx LANG C.UTF-8
set -q PAGER; or set -gx PAGER less
set -q EDITOR; or set -gx EDITOR nano
set -g fish_greeting "WynlandOS -- fish "(string split -f1 ' ' $version)
