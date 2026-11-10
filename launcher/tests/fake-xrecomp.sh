#!/bin/sh
# Test double for xrecomp. Records argv to $FAKE_ARGS_OUT ($# then one arg per line),
# prints JSON chosen by $FAKE_MODE (ok|garbage|hang).
if [ -n "$FAKE_ARGS_OUT" ]; then
    { printf '%s\n' "$#"; for a in "$@"; do printf '%s\n' "$a"; done; } > "$FAKE_ARGS_OUT"
fi
case "$FAKE_MODE" in
    hang) exec sleep 30 ;;
    garbage) echo "garbage" ;;
    *) echo '{"ok":true,"supported":true,"title":"T","title_id":"4D570021","source":"xiso","xbe_sha1":"ab","profile":"P","error":null}' ;;
esac
