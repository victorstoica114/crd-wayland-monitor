#ifndef CRD_PHYSICAL_RESOLUTION_H
#define CRD_PHYSICAL_RESOLUTION_H
#include <glib.h>
gboolean crd_monitor_get_physical_size(guint32 node, guint *width, guint *height);
#ifdef SELF_TEST
void crd_test_physical_resolution(void);
#endif
#endif
