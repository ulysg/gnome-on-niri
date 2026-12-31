#include <dlfcn.h>
#include <gio/gio.h>
#include <string.h>

#define DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER 1
#define DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER 4

typedef GVariant *(*ProxyCallSyncFunc) (GDBusProxy *, const gchar *,
                                        GVariant *, GDBusCallFlags, gint,
                                        GCancellable *, GError **);

static gboolean
is_primary_owner (GVariant *result)
{
  guint32 reply;

  if (result == NULL || !g_variant_is_of_type (result, G_VARIANT_TYPE ("(u)")))
    return FALSE;

  g_variant_get (result, "(u)", &reply);
  return reply == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER ||
         reply == DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER;
}

GVariant *
g_dbus_proxy_call_sync (GDBusProxy     *proxy,
                        const gchar    *method,
                        GVariant       *parameters,
                        GDBusCallFlags  flags,
                        gint            timeout_msec,
                        GCancellable   *cancellable,
                        GError        **error)
{
  static ProxyCallSyncFunc real_call = NULL;
  GVariant *result;
  gboolean replaceable_request = FALSE;
  guint32 request_flags = 0;

  if (real_call == NULL)
    real_call = (ProxyCallSyncFunc) dlsym (RTLD_NEXT,
                                           "g_dbus_proxy_call_sync");

  if (g_strcmp0 (method, "RequestName") == 0 &&
      parameters != NULL &&
      g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(su)")))
    {
      const gchar *name;

      g_variant_get (parameters, "(&su)", &name, &request_flags);
      replaceable_request =
          g_strcmp0 (name, "org.gnome.Shell") == 0 &&
          (request_flags & G_BUS_NAME_OWNER_FLAGS_REPLACE) == 0;
    }

  result = real_call (proxy, method, parameters, flags, timeout_msec,
                      cancellable, error);

  if (!replaceable_request || is_primary_owner (result))
    return result;

  if (result != NULL)
    g_variant_unref (result);
  if (error != NULL)
    g_clear_error (error);

  {
    GVariant *replacement = g_variant_ref_sink (
        g_variant_new ("(su)", "org.gnome.Shell",
                       request_flags | G_BUS_NAME_OWNER_FLAGS_REPLACE));

    result = real_call (proxy, method, replacement, flags, timeout_msec,
                        cancellable, error);
    g_variant_unref (replacement);
  }

  return result;
}
