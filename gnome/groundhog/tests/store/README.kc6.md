# KC-6 interactive Secret Service acceptance

Run on a disposable Linux desktop or build runner with `dbus-daemon`,
`gnome-keyring-daemon`, and GCR 4 development headers. The opt-in cases
start a fresh private bus, keyring and HOME/XDG tree for each run. They
never use the ambient Secret Service. The fixture uses GCR to answer the
real daemon's prompts; the production libsecret client remains unchanged.

From the source directory, after configuring the normal Groundhog test build:

```sh
cmake --build build-audit --target test-groundhog-store-key-keyring
cc -Wall -Wextra -Werror gnome/groundhog/tests/store/kc6-prompter.c \
  $(pkg-config --cflags --libs gcr-4) -o build-audit/kc6-prompter
for scenario in unlock dismiss create; do
  GH_KC6_PROMPTER="$PWD/build-audit/kc6-prompter" GH_KC6_PROMPT_CASE="$scenario" \
    ctest --test-dir build-audit --output-on-failure -R '^groundhog-store-key-keyring$' || exit
done
```

Keep a result for each named scenario. Verify that unlock returns the same
key, dismiss returns `GH_STORE_KEY_ERROR_LOCKED` before the bounded test
deadline, and first open starts without a default collection and creates
one containing the new key. Each case also checks that its prompter was
called. Missing daemons or a skipped case are not acceptance.
