#ifndef GH_ATTACHMENT_PATH_H
#define GH_ATTACHMENT_PATH_H

#include <glib.h>

/* Refuse native-looking GVfs FUSE paths, including resolved symlink aliases. */
gboolean gh_attachment_path_on_remote_mount(const gchar *path);

#endif
