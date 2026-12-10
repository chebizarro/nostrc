#pragma once

#include "gh-buzz-wire.h"

/* Call only after validating the event ID and signature. The caller supplies
 * the pin of the verified workflow channel, never the event's own pubkey. */
const gchar *gh_buzz_workflow_output_owner(const NostrEvent *verified,
                                          const gchar *relay_pin);
