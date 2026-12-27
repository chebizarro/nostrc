/* GnNostrReferenceCard: the one NIP-18 repost / quote / NIP-21 note-reference
 * card for gnostr and Groundhog (nostrc-8xfib.6). Ported from the card row's
 * quote embed (nostr-note-card-row.c set_quote_info) and gnostr's timeline
 * factory resolution, with Groundhog's inert, consent-first behaviour:
 *
 *  - binding only consults the resolver's local lookup; it never fetches;
 *  - "Find on Relays…" is offered only when the resolver can fetch, and
 *    fetching happens only on that click or an explicit
 *    gn_nostr_reference_card_fetch() by the application;
 *  - anything shown is a verified event that matches the reference;
 *  - text only (no images), translated, with an accessible label. */
#ifndef GN_NOSTR_REFERENCE_CARD_H
#define GN_NOSTR_REFERENCE_CARD_H

#include "nostr-gtk-portable-export.h"
#include <gtk/gtk.h>
#include <nostr-gtk-1.0/gn-nostr-reference-resolver.h>

G_BEGIN_DECLS

typedef enum {
  GN_NOSTR_REFERENCE_CARD_ROLE_MENTION, /* a nostr: note/address in the text */
  GN_NOSTR_REFERENCE_CARD_ROLE_QUOTE,   /* kind 1 q tag */
  GN_NOSTR_REFERENCE_CARD_ROLE_REPOST   /* kind 6 / 16 */
} GnNostrReferenceCardRole;

typedef enum {
  GN_NOSTR_REFERENCE_CARD_EMPTY,
  GN_NOSTR_REFERENCE_CARD_INERT,       /* not available locally */
  GN_NOSTR_REFERENCE_CARD_FETCHING,
  GN_NOSTR_REFERENCE_CARD_RESOLVED,
  GN_NOSTR_REFERENCE_CARD_UNAVAILABLE  /* fetched, nothing matching arrived */
} GnNostrReferenceCardState;

#define GN_TYPE_NOSTR_REFERENCE_CARD (gn_nostr_reference_card_get_type())
NOSTR_GTK_PORTABLE_API G_DECLARE_FINAL_TYPE(GnNostrReferenceCard, gn_nostr_reference_card, GN, NOSTR_REFERENCE_CARD, GtkBox)

NOSTR_GTK_PORTABLE_API GtkWidget *gn_nostr_reference_card_new(void);

/* The resolver used for local lookup, author names and fetching (may be NULL:
 * the card then stays inert unless an embedded original verified). */
NOSTR_GTK_PORTABLE_API void gn_nostr_reference_card_set_resolver(GnNostrReferenceCard *self,
                                          GnNostrReferenceResolver *resolver);
/* Points the card at @target (copied). @verified_json is an embedded original
 * (a kind-6 content), shown only if it verifies and matches. NULL clears. */
NOSTR_GTK_PORTABLE_API void gn_nostr_reference_card_set_reference(GnNostrReferenceCard *self,
                                           const GnNostrReference *target,
                                           GnNostrReferenceCardRole role,
                                           const gchar *verified_json);
/* set_reference() from a parsed repost/quote descriptor. */
NOSTR_GTK_PORTABLE_API void gn_nostr_reference_card_set_descriptor(GnNostrReferenceCard *self,
                                            const GnNostrRepostDescriptor *descriptor);
/* Optional attribution for a bound REPOST reference. Set after binding.
 * NULL hides it; an empty name uses the translated "Someone". A new binding
 * clears attribution. This never changes the referenced author or fetches. */
NOSTR_GTK_PORTABLE_API void gn_nostr_reference_card_set_reposter(GnNostrReferenceCard *self,
                                                               const gchar *display_name);
/* (transfer full): localized attribution for hosts rendering the referenced
 * note themselves. The result is plain text, not markup. */
NOSTR_GTK_PORTABLE_API gchar *gn_nostr_reference_format_repost_attribution(const gchar *display_name);

/* An application-side cached preview (e.g. gnostr's timeline view model):
 * shows @author_name/@content as RESOLVED without a lookup. */
NOSTR_GTK_PORTABLE_API void gn_nostr_reference_card_set_preview(GnNostrReferenceCard *self,
                                         const gchar *author_name,
                                         const gchar *content);
/* Explicit fetch through the resolver. FALSE when nothing was started
 * (no reference, already resolved/fetching, or the resolver cannot fetch). */
NOSTR_GTK_PORTABLE_API gboolean gn_nostr_reference_card_fetch(GnNostrReferenceCard *self);

NOSTR_GTK_PORTABLE_API GnNostrReferenceCardState gn_nostr_reference_card_get_state(GnNostrReferenceCard *self);
NOSTR_GTK_PORTABLE_API const GnNostrReference *gn_nostr_reference_card_get_reference(GnNostrReferenceCard *self);
/* The verified note, when RESOLVED from an event (not a preview). */
NOSTR_GTK_PORTABLE_API const GnNostrResolvedNote *gn_nostr_reference_card_get_note(GnNostrReferenceCard *self);

/* The translated one-line description of an unresolved reference, e.g.
 * "Quoted Nostr note: 0123456789ab". */
NOSTR_GTK_PORTABLE_API gchar *gn_nostr_reference_dup_summary(const GnNostrReference *reference,
                                      GnNostrReferenceCardRole role);

G_END_DECLS
#endif
