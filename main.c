#include <gtk/gtk.h>
#include <NetworkManager.h>
#include <stdlib.h>
#include <string.h>

#define UI_FILE "/usr/share/mintcontrol/control-center.ui"
#define CSS_FILE "/usr/share/mintcontrol/style.css"

/* How long to wait after the last slider change before invoking the
 * system tool, so a drag gesture results in one subprocess, not many. */
#define SLIDER_APPLY_DELAY_MS 150

typedef struct {
    GtkBuilder *builder;
    NMClient *nm_client;
    NMDeviceWifi *wifi_device;
    GtkToggleButton *wifi_toggle;
    GtkLabel *network_status;
    GtkWidget *networks_button;
    gboolean updating_wifi_toggle;

    GtkAdjustment *volume_adjustment;
    GtkAdjustment *brightness_adjustment;
    gboolean updating_sliders;
    guint volume_apply_source;
    guint brightness_apply_source;

    GtkToggleButton *bluetooth_toggle;
    GtkToggleButton *airplane_toggle;
    GtkToggleButton *dnd_toggle;
    GtkToggleButton *notifications_toggle;
    GtkLabel *power_status;
    GtkWidget *power_icon;
    GtkLabel *media_title;
    GtkLabel *media_artist;
    GtkButton *media_play_pause;
    GDBusConnection *session_bus;
    gchar *mpris_bus;
    guint media_tick_source;
    guint power_tick_source;
    gboolean updating_toggles;
} App;

typedef struct {
    App *app;
    NMAccessPoint *ap;
    gchar *ssid;
    gboolean secured;
    gboolean enterprise;
} NetworkChoice;

/* ------------------------------------------------------------------ */
/* Volume and brightness                                              */
/* ------------------------------------------------------------------ */

/*
 * The two sliders are wired to the adjustments named volume_adjustment
 * and brightness_adjustment in control-center.ui. All external tools are
 * executed through g_spawn_sync() with argument arrays, so no shell is
 * involved and nothing can be injected through values or file names.
 */

/*
 * Run argv (an argument array, no shell) and capture its stdout.
 * Returns the output as a string, or NULL if the program could not be
 * started or exited with a non-zero status.
 */
static gchar *
run_command_sync(gchar **argv)
{
    gchar *stdout_data = NULL;
    gint exit_status = -1;
    GError *error = NULL;

    if (!g_spawn_sync(NULL, argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, &stdout_data, NULL, &exit_status, &error)) {
        g_debug("%s could not be started: %s", argv[0],
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return NULL;
    }

    if (exit_status != 0) {
        g_debug("%s exited with status %d", argv[0], exit_status);
        g_free(stdout_data);
        return NULL;
    }

    return stdout_data;
}

/*
 * Run argv (an argument array, no shell) and wait for it to finish.
 * Failures are logged, never fatal: the sliders simply stop working
 * if pactl or brightnessctl is unavailable.
 */
static void
run_command_quietly(gchar **argv)
{
    gint exit_status = -1;
    GError *error = NULL;

    if (!g_spawn_sync(NULL, argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, &exit_status, &error)) {
        g_warning("%s could not be started: %s", argv[0],
                  error ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }

    if (exit_status != 0)
        g_warning("%s exited with status %d", argv[0], exit_status);
}

/*
 * Find the first run of digits immediately followed by '%' in text and
 * return it as an integer. Returns -1 when nothing matches. This works
 * for both `pactl get-sink-volume` output ("Volume: front-left: 45875 /
 * 70% / ...") and `brightnessctl -m info` output (...,70%,1.00).
 */
static gint
parse_first_percent(const gchar *text)
{
    if (!text)
        return -1;

    for (const gchar *p = text; *p; p++) {
        if (!g_ascii_isdigit(*p))
            continue;

        const gchar *digits = p;
        while (g_ascii_isdigit(*p))
            p++;

        if (*p == '%')
            return atoi(digits);

        if (!*p)
            break;
    }

    return -1;
}

static gint
read_system_volume(void)
{
    gchar *argv[] = { "pactl", "get-sink-volume", "@DEFAULT_SINK@", NULL };
    gchar *output = run_command_sync(argv);
    gint percent = parse_first_percent(output);

    g_free(output);
    return percent; /* -1 when pactl is missing or no default sink exists */
}

static gint
read_system_brightness(void)
{
    gchar *argv[] = { "brightnessctl", "-m", "info", NULL };
    gchar *output = run_command_sync(argv);
    gint percent = parse_first_percent(output);

    g_free(output);
    return percent; /* -1 when brightnessctl is missing or no backlight */
}

static void
apply_volume(gint percent)
{
    gchar value[16];
    gchar *argv[] = { "pactl", "set-sink-volume", "@DEFAULT_SINK@", value, NULL };

    g_snprintf(value, sizeof(value), "%d%%", CLAMP(percent, 0, 100));
    run_command_quietly(argv);
}

static void
apply_brightness(gint percent)
{
    gchar value[16];
    gchar *argv[] = { "brightnessctl", "set", value, NULL };

    g_snprintf(value, sizeof(value), "%d%%", CLAMP(percent, 0, 100));
    run_command_quietly(argv);
}

static gboolean
volume_apply_now(gpointer user_data)
{
    App *app = user_data;

    app->volume_apply_source = 0;
    apply_volume((gint)(gtk_adjustment_get_value(app->volume_adjustment) + 0.5));
    return G_SOURCE_REMOVE;
}

static gboolean
brightness_apply_now(gpointer user_data)
{
    App *app = user_data;

    app->brightness_apply_source = 0;
    apply_brightness((gint)(gtk_adjustment_get_value(app->brightness_adjustment) + 0.5));
    return G_SOURCE_REMOVE;
}

static void
on_volume_value_changed(GtkAdjustment *adjustment, gpointer user_data)
{
    App *app = user_data;

    (void)adjustment;

    /* Skip programmatic updates made while initialising the sliders. */
    if (app->updating_sliders)
        return;

    if (app->volume_apply_source)
        g_source_remove(app->volume_apply_source);
    app->volume_apply_source =
        g_timeout_add(SLIDER_APPLY_DELAY_MS, volume_apply_now, app);
}

static void
on_brightness_value_changed(GtkAdjustment *adjustment, gpointer user_data)
{
    App *app = user_data;

    (void)adjustment;

    if (app->updating_sliders)
        return;

    if (app->brightness_apply_source)
        g_source_remove(app->brightness_apply_source);
    app->brightness_apply_source =
        g_timeout_add(SLIDER_APPLY_DELAY_MS, brightness_apply_now, app);
}

/*
 * Connect both adjustments, read the current system values and move the
 * sliders to them. The updating_sliders guard keeps the initial value
 * changes from being mistaken for user input, so nothing is applied to
 * the system while starting up.
 */
static void
init_sliders(App *app)
{
    gint volume = read_system_volume();
    gint brightness = read_system_brightness();

    g_signal_connect(app->volume_adjustment, "value-changed",
                     G_CALLBACK(on_volume_value_changed), app);
    g_signal_connect(app->brightness_adjustment, "value-changed",
                     G_CALLBACK(on_brightness_value_changed), app);

    app->updating_sliders = TRUE;
    if (volume >= 0)
        gtk_adjustment_set_value(app->volume_adjustment,
                                 CLAMP(volume, 0, 100));
    if (brightness >= 0)
        gtk_adjustment_set_value(app->brightness_adjustment,
                                 CLAMP(brightness, 0, 100));
    app->updating_sliders = FALSE;
}

/* ------------------------------------------------------------------ */
/* Bluetooth and airplane mode                                        */
/* ------------------------------------------------------------------ */

/*
 * libnm does not cover Bluetooth, so bluetoothctl is used instead.
 * `bluetoothctl show` prints a controller block containing a
 * "Powered: yes" / "Powered: no" line; parse_powered_line() extracts
 * that as 1, 0, or -1 when it cannot be determined (no controller or
 * the tool missing).
 */
static gint
parse_powered_line(const gchar *output)
{
    if (!output)
        return -1;

    gint result = -1;
    gchar **lines = g_strsplit(output, "\n", -1);
    for (gchar **line = lines; *line; line++) {
        gchar *trimmed = g_strstrip(*line);
        if (g_str_has_prefix(trimmed, "Powered:")) {
            const gchar *value = g_strstrip(trimmed + strlen("Powered:"));
            result = g_ascii_strcasecmp(value, "yes") == 0 ? 1 : 0;
            break;
        }
    }
    g_strfreev(lines);
    return result;
}

static gint
read_bluetooth_powered(void)
{
    gchar *argv[] = { "bluetoothctl", "show", NULL };
    gchar *output = run_command_sync(argv);
    gint powered = parse_powered_line(output);

    g_free(output);
    return powered;
}

static void
apply_bluetooth(gboolean enabled)
{
    if (enabled) {
        gchar *unblock[] = {
            "pkexec", "rfkill", "unblock", "bluetooth", NULL
        };
        run_command_quietly(unblock);
    }

    gchar *power[] = {
        "bluetoothctl", "power",
        enabled ? "on" : "off", NULL
    };
    run_command_quietly(power);
}

/*
 * Read the radios and sync the Bluetooth and airplane toggles. The
 * airplane toggle reflects "all radios off": wireless disabled and
 * Bluetooth powered down (or absent).
 */
static void
refresh_toggle_ui(App *app)
{
    gint bluetooth = read_bluetooth_powered();

    app->updating_toggles = TRUE;
    if (app->bluetooth_toggle && bluetooth >= 0)
        gtk_toggle_button_set_active(app->bluetooth_toggle, bluetooth == 1);

    if (app->nm_client && app->airplane_toggle) {
        gboolean wifi_on = nm_client_wireless_get_enabled(app->nm_client);
        gtk_toggle_button_set_active(app->airplane_toggle,
                                     !wifi_on && bluetooth != 1);
    }
    app->updating_toggles = FALSE;
}

static gboolean
refresh_toggle_ui_idle(gpointer user_data)
{
    refresh_toggle_ui(user_data);
    return G_SOURCE_REMOVE;
}

static void
on_bluetooth_toggled(GtkToggleButton *button, gpointer user_data)
{
    App *app = user_data;

    if (app->updating_toggles)
        return;

    apply_bluetooth(gtk_toggle_button_get_active(button));
    /* bluetoothctl applies asynchronously; read the result back. */
    g_timeout_add(1200, refresh_toggle_ui_idle, app);
}

static void
on_airplane_toggled(GtkToggleButton *button, gpointer user_data)
{
    App *app = user_data;

    if (app->updating_toggles)
        return;

    gboolean on = gtk_toggle_button_get_active(button);
    if (app->nm_client)
        nm_client_wireless_set_enabled(app->nm_client, !on);
    apply_bluetooth(!on);
    g_timeout_add(1500, refresh_toggle_ui_idle, app);
}

/* ------------------------------------------------------------------ */
/* Do Not Disturb, notifications, night light                         */
/* ------------------------------------------------------------------ */

/*
 * These toggles are bound directly to Cinnamon's GSettings keys, so
 * they apply immediately, follow changes made anywhere else, and are
 * disabled (with a tooltip) if the schema is not present.
 */
static gboolean
settings_schema_exists(const gchar *name)
{
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema;
    gboolean exists = FALSE;

    if (!source)
        return FALSE;

    schema = g_settings_schema_source_lookup(source, name, TRUE);
    if (schema) {
        exists = TRUE;
        g_settings_schema_unref(schema);
    }
    return exists;
}

static gboolean
bool_get_mapping(GValue *value, GVariant *variant, gpointer user_data)
{
    (void)user_data;
    g_value_set_boolean(value, g_variant_get_boolean(variant));
    return TRUE;
}

static GVariant *
bool_set_mapping(const GValue *value, const GVariantType *expected,
                 gpointer user_data)
{
    (void)expected;
    (void)user_data;
    return g_variant_new_boolean(g_value_get_boolean(value));
}

/* Mute controls the default audio sink through PulseAudio/PipeWire. */
static gboolean
read_system_muted(void)
{
    gchar *argv[] = {
        "pactl", "get-sink-mute", "@DEFAULT_SINK@", NULL
    };
    gchar *output = run_command_sync(argv);
    gboolean muted = output && strstr(output, "yes") != NULL;
    g_free(output);
    return muted;
}

static void
apply_mute(gboolean muted)
{
    gchar *argv[] = {
        "pactl", "set-sink-mute", "@DEFAULT_SINK@",
        muted ? "1" : "0", NULL
    };
    run_command_quietly(argv);
}

static void
on_mute_toggled(GtkToggleButton *button, gpointer user_data)
{
    (void)user_data;
    apply_mute(gtk_toggle_button_get_active(button));
}

static void
bind_bool_setting(GtkToggleButton *toggle, const gchar *schema_name,
                  const gchar *key,
                  GSettingsBindGetMapping get_map,
                  GSettingsBindSetMapping set_map)
{
    GSettings *settings;

    if (!toggle)
        return;

    if (!settings_schema_exists(schema_name)) {
        gtk_widget_set_sensitive(GTK_WIDGET(toggle), FALSE);
        gtk_widget_set_tooltip_text(GTK_WIDGET(toggle),
                                    "This feature requires Cinnamon");
        return;
    }

    settings = g_settings_new(schema_name);
    if (get_map && set_map)
        g_settings_bind_with_mapping(settings, key, G_OBJECT(toggle),
                                     "active", G_SETTINGS_BIND_DEFAULT,
                                     get_map, set_map, NULL, NULL);
    else
        g_settings_bind(settings, key, G_OBJECT(toggle), "active",
                        G_SETTINGS_BIND_DEFAULT);
    g_object_unref(settings);
}

/* ------------------------------------------------------------------ */
/* Media controls (MPRIS)                                             */
/* ------------------------------------------------------------------ */

/*
 * Media players expose the standard MPRIS D-Bus interface under a bus
 * name beginning with org.mpris.MediaPlayer2. The buttons send the
 * Player methods; the Now playing labels and the play/pause icon are
 * refreshed from the player's Properties every few seconds. All calls
 * are asynchronous, so a slow or vanished player never blocks the UI.
 */
static gchar *
pick_mpris_name(GVariant *array)
{
    gsize len = 0;
    const gchar **names = g_variant_get_strv(array, &len);
    gchar *result = NULL;

    /* Iterate with the explicit length; never rely on the NULL
     * terminator of a borrowed strv. */
    for (gsize i = 0; names && i < len; i++)
        if (g_str_has_prefix(names[i], "org.mpris.MediaPlayer2.")) {
            result = g_strdup(names[i]);
            break;
        }

    if (names)
        g_free(names);
    return result;
}

static const gchar *
power_state_text(guint state)
{
    switch (state) {
    case 1: return "Charging";
    case 2: return "Discharging";
    case 3: return "Empty";
    case 4: return "Fully charged";
    case 5: return "Pending charge";
    case 6: return "Pending discharge";
    default: return NULL;
    }
}

/* Extract title and artist from an MPRIS a{sv} metadata dictionary. */
static void
parse_metadata(GVariant *metadata, gchar **title, gchar **artist)
{
    GVariant *value;

    *title = NULL;
    *artist = NULL;

    value = g_variant_lookup_value(metadata, "xesam:title",
                                   G_VARIANT_TYPE_STRING);
    if (value) {
        *title = g_variant_dup_string(value, NULL);
        g_variant_unref(value);
    }

    value = g_variant_lookup_value(metadata, "xesam:artist",
                                   G_VARIANT_TYPE_STRING_ARRAY);
    if (value && g_variant_n_children(value) > 0) {
        GVariant *first = g_variant_get_child_value(value, 0);
        *artist = g_variant_dup_string(first, NULL);
        g_variant_unref(first);
    }
    if (value)
        g_variant_unref(value);

    /* Fall back to the file name of the playing URL. */
    if (!*title) {
        value = g_variant_lookup_value(metadata, "xesam:url",
                                       G_VARIANT_TYPE_STRING);
        if (value) {
            const gchar *url = g_variant_get_string(value, NULL);
            gchar *unescaped = g_uri_unescape_string(url, NULL);
            if (unescaped)
                *title = g_path_get_basename(unescaped);
            g_free(unescaped);
            g_variant_unref(value);
        }
    }
}

typedef struct {
    App *app;
    gint kind; /* 0 = name list, 1 = metadata, 2 = playback status */
} MediaQuery;

static MediaQuery *
media_query_new(App *app, gint kind)
{
    MediaQuery *query = g_new(MediaQuery, 1);
    query->app = app;
    query->kind = kind;
    return query;
}

static void
set_media_info(App *app, GVariant *metadata)
{
    gchar *title = NULL;
    gchar *artist = NULL;

    parse_metadata(metadata, &title, &artist);
    if (app->media_title)
        gtk_label_set_text(app->media_title,
                           (title && *title) ? title : "Unknown title");
    if (app->media_artist)
        gtk_label_set_text(app->media_artist,
                           (artist && *artist) ? artist : "Unknown artist");
    g_free(title);
    g_free(artist);
}

static void
set_media_idle_labels(App *app)
{
    if (app->media_title)
        gtk_label_set_text(app->media_title, "Nothing playing");
    if (app->media_artist)
        gtk_label_set_text(app->media_artist,
                           "Your media player will appear here");
    if (app->media_play_pause)
        gtk_button_set_label(app->media_play_pause, "▶");
}

static void
media_get_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MediaQuery *query = user_data;
    App *app = query->app;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &error);

    if (!reply) {
        g_debug("Could not read player property: %s",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        g_free(query);
        return;
    }

    GVariant *value = NULL;
    g_variant_get(reply, "(v)", &value);

    if (query->kind == 1) {
        set_media_info(app, value);
    } else {
        gboolean playing = g_strcmp0(g_variant_get_string(value, NULL),
                                     "Playing") == 0;
        if (app->media_play_pause)
            gtk_button_set_label(app->media_play_pause,
                                 playing ? "⏸" : "▶");
    }

    g_variant_unref(value);
    g_variant_unref(reply);
    g_free(query);
}

static void
media_names_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MediaQuery *query = user_data;
    App *app = query->app;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &error);

    if (!reply) {
        g_debug("Could not list D-Bus names: %s",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        g_free(query);
        return;
    }

    /* The reply is a tuple (as); take the array as a child variant and
     * read it with g_variant_get_strv + explicit length. (The
     * g_variant_get "(as)" dup path has proven unreliable here.) */
    GVariant *names_array = g_variant_get_child_value(reply, 0);
    g_variant_unref(reply);

    g_free(app->mpris_bus);
    app->mpris_bus = pick_mpris_name(names_array);
    g_variant_unref(names_array);

    if (!app->mpris_bus) {
        set_media_idle_labels(app);
        g_free(query);
        return;
    }

    g_dbus_connection_call(app->session_bus, app->mpris_bus,
                           "/org/mpris/MediaPlayer2",
                           "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)",
                                         "org.mpris.MediaPlayer2.Player",
                                         "Metadata"),
                           G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL,
                           media_get_done, media_query_new(app, 1));
    g_dbus_connection_call(app->session_bus, app->mpris_bus,
                           "/org/mpris/MediaPlayer2",
                           "org.freedesktop.DBus.Properties", "Get",
                           g_variant_new("(ss)",
                                         "org.mpris.MediaPlayer2.Player",
                                         "PlaybackStatus"),
                           G_VARIANT_TYPE("(v)"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL,
                           media_get_done, media_query_new(app, 2));
    g_free(query);
}

static void
media_refresh(App *app)
{
    if (!app->session_bus)
        return;

    g_dbus_connection_call(app->session_bus, "org.freedesktop.DBus",
                           "/org/freedesktop/DBus", "org.freedesktop.DBus",
                           "ListNames", NULL, G_VARIANT_TYPE("(as)"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL,
                           media_names_done, media_query_new(app, 0));
}

static gboolean
media_refresh_idle(gpointer user_data)
{
    media_refresh(user_data);
    return G_SOURCE_REMOVE;
}

static gboolean
media_tick(gpointer user_data)
{
    media_refresh(user_data);
    return G_SOURCE_CONTINUE;
}

static void
media_send_simple(App *app, const gchar *method)
{
    if (!app->session_bus)
        return;

    if (!app->mpris_bus) {
        if (app->media_artist)
            gtk_label_set_text(app->media_artist,
                               "No media player is running");
        return;
    }

    g_dbus_connection_call(app->session_bus, app->mpris_bus,
                           "/org/mpris/MediaPlayer2",
                           "org.mpris.MediaPlayer2.Player", method,
                           NULL, NULL, G_DBUS_CALL_FLAGS_NONE, -1,
                           NULL, NULL, NULL);
    g_timeout_add(500, media_refresh_idle, app);
}

static void
on_media_previous_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    media_send_simple(user_data, "Previous");
}

static void
on_media_play_pause_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    media_send_simple(user_data, "PlayPause");
}

static void
on_media_next_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    media_send_simple(user_data, "Next");
}

/* ------------------------------------------------------------------ */
/* Power status (UPower)                                              */
/* ------------------------------------------------------------------ */

static void
power_status_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    App *app = user_data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(
        G_DBUS_CONNECTION(source), result, &error);

    if (!reply) {
        g_debug("Could not read UPower status: %s",
                error ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }

    GVariant *props = NULL;
    g_variant_get(reply, "(a{sv})", &props);

    guint type = 0;
    guint state = 0;
    gdouble percent = 0.0;
    gchar *icon_name = NULL;
    GVariantIter iter;
    GVariant *entry;

    g_variant_iter_init(&iter, props);
    while ((entry = g_variant_iter_next_value(&iter))) {
        const gchar *key = NULL;
        GVariant *value = NULL;
        g_variant_get(entry, "{&sv}", &key, &value);
        if (g_strcmp0(key, "Type") == 0)
            type = g_variant_get_uint32(value);
        else if (g_strcmp0(key, "State") == 0)
            state = g_variant_get_uint32(value);
        else if (g_strcmp0(key, "Percentage") == 0)
            percent = g_variant_get_double(value);
        else if (g_strcmp0(key, "IconName") == 0)
            icon_name = g_variant_dup_string(value, NULL);
        g_variant_unref(value);
        g_variant_unref(entry);
    }

    if (app->power_status) {
        const gchar *state_text = power_state_text(state);
        gchar *text = (type == 2)
            ? g_strdup_printf("Battery %.0f%%%s%s", percent,
                              state_text ? " · " : "",
                              state_text ? state_text : "")
            : g_strdup("AC power");
        gtk_label_set_text(app->power_status, text);
        g_free(text);
    }

    if (app->power_icon && icon_name && *icon_name)
        gtk_image_set_from_icon_name(GTK_IMAGE(app->power_icon), icon_name,
                                     GTK_ICON_SIZE_BUTTON);

    g_free(icon_name);
    g_variant_unref(props);
    g_variant_unref(reply);
}

static void
refresh_power_status(App *app)
{
    if (!app->session_bus)
        return;

    g_dbus_connection_call(app->session_bus, "org.freedesktop.UPower",
                           "/org/freedesktop/UPower/DisplayDevice",
                           "org.freedesktop.DBus.Properties", "GetAll",
                           g_variant_new("(s)",
                                         "org.freedesktop.UPower.Device"),
                           G_VARIANT_TYPE("(a{sv})"),
                           G_DBUS_CALL_FLAGS_NONE, 3000, NULL,
                           power_status_done, app);
}

static gboolean
power_tick(gpointer user_data)
{
    refresh_power_status(user_data);
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Wi-Fi                                                              */
/* ------------------------------------------------------------------ */

static void
set_network_status(App *app, const gchar *message)
{
    if (app->network_status)
        gtk_label_set_text(app->network_status, message);
}

static gchar *
access_point_ssid(NMAccessPoint *ap)
{
    GBytes *bytes = nm_access_point_get_ssid(ap);
    if (!bytes)
        return g_strdup("Hidden network");

    gsize len = 0;
    const guint8 *data = g_bytes_get_data(bytes, &len);
    gchar *ssid = nm_utils_ssid_to_utf8(data, len);
    return (ssid && *ssid) ? ssid : g_strdup("Hidden network");
}

static void
refresh_wifi_ui(App *app)
{
    if (!app->nm_client)
        return;

    gboolean enabled = nm_client_wireless_get_enabled(app->nm_client);

    app->updating_wifi_toggle = TRUE;
    gtk_toggle_button_set_active(app->wifi_toggle, enabled);
    app->updating_wifi_toggle = FALSE;

    app->wifi_device = NULL;
    const GPtrArray *devices = nm_client_get_devices(app->nm_client);
    for (guint i = 0; devices && i < devices->len; i++) {
        NMDevice *device = g_ptr_array_index((GPtrArray *)devices, i);
        if (NM_IS_DEVICE_WIFI(device)) {
            app->wifi_device = NM_DEVICE_WIFI(device);
            break;
        }
    }

    if (!enabled) {
        set_network_status(app, "Wi-Fi is turned off");
        gtk_widget_set_sensitive(app->networks_button, FALSE);
        return;
    }

    gtk_widget_set_sensitive(app->networks_button, app->wifi_device != NULL);

    if (app->wifi_device) {
        NMAccessPoint *ap =
            nm_device_wifi_get_active_access_point(app->wifi_device);
        if (ap) {
            gchar *ssid = access_point_ssid(ap);
            gchar *message = g_strdup_printf("Connected to %s", ssid);
            set_network_status(app, message);
            g_free(message);
            g_free(ssid);
            return;
        }
    }

    set_network_status(app, "Wi-Fi is on · Not connected");
}

static void
on_wifi_toggled(GtkToggleButton *button, gpointer user_data)
{
    App *app = user_data;

    if (app->updating_wifi_toggle || !app->nm_client)
        return;

    gboolean enabled = gtk_toggle_button_get_active(button);
    nm_client_wireless_set_enabled(app->nm_client, enabled);
    set_network_status(app, enabled ? "Turning Wi-Fi on…" : "Turning Wi-Fi off…");
}

static void
on_nm_changed(GObject *object, GParamSpec *pspec, gpointer user_data)
{
    (void)object;
    (void)pspec;
    refresh_wifi_ui(user_data);
}

static void
load_css(void)
{
    GtkCssProvider *provider = gtk_css_provider_new();
    GError *error = NULL;

    if (gtk_css_provider_load_from_path(provider, CSS_FILE, &error)) {
        GdkScreen *screen = gdk_screen_get_default();
        if (screen)
            gtk_style_context_add_provider_for_screen(
                screen, GTK_STYLE_PROVIDER(provider),
                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    } else {
        g_printerr("Could not load %s: %s\n", CSS_FILE,
                   error ? error->message : "unknown error");
        g_clear_error(&error);
    }

    g_object_unref(provider);
}

static void
network_choice_free(gpointer data)
{
    NetworkChoice *choice = data;
    if (!choice)
        return;
    g_clear_object(&choice->ap);
    g_free(choice->ssid);
    g_free(choice);
}

static void
connect_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    App *app = user_data;
    GError *error = NULL;
    NMActiveConnection *active =
        nm_client_add_and_activate_connection_finish(
            NM_CLIENT(source), result, &error);

    if (!active) {
        gchar *message = g_strdup_printf(
            "Connection failed: %s",
            error ? error->message : "unknown NetworkManager error");
        set_network_status(app, message);
        g_warning("%s", message);
        g_free(message);
        g_clear_error(&error);
    } else {
        set_network_status(app, "Connecting…");
        g_object_unref(active);
    }

    refresh_wifi_ui(app);
}

static void
start_connection(NetworkChoice *choice, const gchar *password)
{
    App *app = choice->app;
    GError *error = NULL;
    GBytes *ssid_bytes = nm_access_point_get_ssid(choice->ap);

    if (!app->nm_client || !app->wifi_device || !ssid_bytes) {
        set_network_status(app, "Cannot connect to this network");
        return;
    }

    NMConnection *connection = nm_simple_connection_new();
    NMSettingConnection *s_con = NM_SETTING_CONNECTION(
        nm_setting_connection_new());
    NMSettingWireless *s_wifi = NM_SETTING_WIRELESS(
        nm_setting_wireless_new());

    gchar *uuid = nm_utils_uuid_generate();
    g_object_set(G_OBJECT(s_con),
                 NM_SETTING_CONNECTION_ID, choice->ssid,
                 NM_SETTING_CONNECTION_UUID, uuid,
                 NM_SETTING_CONNECTION_TYPE,
                 NM_SETTING_WIRELESS_SETTING_NAME,
                 NULL);
    g_free(uuid);

    g_object_set(G_OBJECT(s_wifi), NM_SETTING_WIRELESS_SSID, ssid_bytes, NULL);
    g_object_set(G_OBJECT(s_wifi),
                 NM_SETTING_WIRELESS_MODE, "infrastructure",
                 NULL);

    nm_connection_add_setting(connection, NM_SETTING(s_con));
    nm_connection_add_setting(connection, NM_SETTING(s_wifi));

    if (choice->secured) {
        NMSettingWirelessSecurity *s_sec =
            NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
        g_object_set(G_OBJECT(s_sec),
                     NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, "wpa-psk",
                     NM_SETTING_WIRELESS_SECURITY_PSK, password,
                     NULL);
        nm_connection_add_setting(connection, NM_SETTING(s_sec));
    }

    set_network_status(app, "Connecting…");
    nm_client_add_and_activate_connection_async(
        app->nm_client, connection, NM_DEVICE(app->wifi_device),
        nm_object_get_path(NM_OBJECT(choice->ap)),
        NULL, connect_done, app);

    g_object_unref(connection);
    (void)error;
}

static void
on_show_password_toggled(GtkToggleButton *toggle, gpointer user_data)
{
    GtkEntry *entry = GTK_ENTRY(user_data);
    gtk_entry_set_visibility(entry, gtk_toggle_button_get_active(toggle));
}

static void
on_network_list_response(GtkDialog *dialog, gint response, gpointer user_data)
{
    (void)response;
    (void)user_data;
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void
password_dialog_response(GtkDialog *dialog, gint response, gpointer user_data)
{
    NetworkChoice *choice = user_data;

    if (response == GTK_RESPONSE_ACCEPT) {
        GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "password-entry");
        const gchar *password = gtk_entry_get_text(GTK_ENTRY(entry));

        if (choice->secured && (!password || !*password)) {
            GtkWidget *message = gtk_message_dialog_new(
                GTK_WINDOW(dialog), GTK_DIALOG_MODAL,
                GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                "Enter the Wi-Fi password first.");
            gtk_dialog_run(GTK_DIALOG(message));
            gtk_widget_destroy(message);
            return;
        }

        start_connection(choice, password);
    }

    gtk_widget_destroy(GTK_WIDGET(dialog));
    network_choice_free(choice);
}

static void
show_password_dialog(NetworkChoice *choice)
{
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        choice->ssid,
        NULL,
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Connect", GTK_RESPONSE_ACCEPT,
        NULL);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    gtk_container_add(GTK_CONTAINER(content), box);

    gchar *description = g_strdup_printf(
        choice->secured ? "Enter the password for %s." :
                          "Connect to the open network %s?",
        choice->ssid);
    GtkWidget *label = gtk_label_new(description);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    g_free(description);

    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Wi-Fi password");
    gtk_widget_set_sensitive(entry, choice->secured);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(dialog), "password-entry", entry);

    GtkWidget *show = gtk_check_button_new_with_label("Show password");
    gtk_widget_set_sensitive(show, choice->secured);
    g_signal_connect(show, "toggled",
                     G_CALLBACK(on_show_password_toggled), entry);
    gtk_box_pack_start(GTK_BOX(box), show, FALSE, FALSE, 0);

    g_signal_connect(dialog, "response",
                     G_CALLBACK(password_dialog_response), choice);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 420, 380);
    gtk_window_set_resizable(GTK_WINDOW(dialog), TRUE);
    gtk_widget_show_all(dialog);
}

typedef struct {
    App *app;
    gchar *scan_error;
} ScanResult;

static void
on_network_row_clicked(GtkButton *button, gpointer user_data)
{
    (void)user_data;

    NetworkChoice *choice = g_object_steal_data(
        G_OBJECT(button), "network-choice");

    if (!choice)
        return;

    if (choice->enterprise) {
        GtkWidget *message = gtk_message_dialog_new(
            NULL, GTK_DIALOG_MODAL,
            GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE,
            "Enterprise Wi-Fi is not supported yet.");
        gtk_dialog_run(GTK_DIALOG(message));
        gtk_widget_destroy(message);
        network_choice_free(choice);
        return;
    }

    show_password_dialog(choice);
}

static gboolean
show_network_list_delayed(gpointer user_data)
{
    ScanResult *scan = user_data;
    App *app = scan->app;

    const GPtrArray *aps = app->wifi_device
        ? nm_device_wifi_get_access_points(app->wifi_device) : NULL;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(
        "Available Wi-Fi networks", NULL,
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Close", GTK_RESPONSE_CLOSE, NULL);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_pack_start(GTK_BOX(content), box, TRUE, TRUE, 0);

    if (scan->scan_error) {
        GtkWidget *warning = gtk_label_new(scan->scan_error);
        gtk_label_set_line_wrap(GTK_LABEL(warning), TRUE);
        gtk_widget_set_halign(warning, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(box), warning, FALSE, FALSE, 0);
    }

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(
        GTK_SCROLLED_WINDOW(scroll),
        GTK_POLICY_NEVER,
        GTK_POLICY_AUTOMATIC
    );
    gtk_widget_set_size_request(scroll, 380, 300);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);

    GtkWidget *list = gtk_list_box_new();
    gtk_container_add(GTK_CONTAINER(scroll), list);

    guint shown = 0;
    for (guint i = 0; aps && i < aps->len; i++) {
        NMAccessPoint *ap = g_ptr_array_index((GPtrArray *)aps, i);
        gchar *ssid = access_point_ssid(ap);

        if (g_strcmp0(ssid, "Hidden network") == 0) {
            g_free(ssid);
            continue;
        }

        guint32 wpa = nm_access_point_get_wpa_flags(ap);
        guint32 rsn = nm_access_point_get_rsn_flags(ap);
        gboolean secured = (wpa != NM_802_11_AP_SEC_NONE ||
                            rsn != NM_802_11_AP_SEC_NONE);
        gboolean enterprise =
            ((wpa | rsn) & NM_802_11_AP_SEC_KEY_MGMT_802_1X) != 0;

        guint32 strength = nm_access_point_get_strength(ap);
        gchar *row_text = g_strdup_printf(
            "%s     %u%%     %s", ssid, strength,
            enterprise ? "Enterprise (not supported)" :
            secured ? "Secured" : "Open");

        GtkWidget *row_button = gtk_button_new_with_label(row_text);
        gtk_widget_set_hexpand(row_button, TRUE);
        gtk_container_add(GTK_CONTAINER(list), row_button);

        NetworkChoice *choice = g_new0(NetworkChoice, 1);
        choice->app = app;
        choice->ap = g_object_ref(ap);
        choice->ssid = ssid;
        choice->secured = secured;
        choice->enterprise = enterprise;

        g_signal_connect(row_button, "clicked",
                         G_CALLBACK(on_network_row_clicked), choice);
        g_object_set_data_full(G_OBJECT(row_button), "network-choice",
                               choice, network_choice_free);
        g_free(row_text);
        shown++;
    }

    if (!shown) {
        const gchar *message = scan->scan_error
            ? "No networks are currently available. Check that Wi-Fi is enabled and the adapter is ready, then scan again."
            : "The scan completed, but NetworkManager has not reported any visible networks yet. Close this window and try again.";
        GtkWidget *empty = gtk_label_new(message);
        gtk_label_set_line_wrap(GTK_LABEL(empty), TRUE);
        gtk_widget_set_margin_top(empty, 12);
        gtk_widget_set_margin_bottom(empty, 12);
        gtk_container_add(GTK_CONTAINER(list), empty);
    }

    gtk_window_set_default_size(GTK_WINDOW(dialog), 420, 380);
    g_signal_connect(dialog, "response",
                     G_CALLBACK(on_network_list_response), NULL);
    gtk_widget_show_all(dialog);

    g_free(scan->scan_error);
    g_free(scan);
    return G_SOURCE_REMOVE;
}

static void
show_network_list_after_scan(GObject *source, GAsyncResult *result,
                             gpointer user_data)
{
    App *app = user_data;
    GError *error = NULL;

    gboolean success = nm_device_wifi_request_scan_finish(
        NM_DEVICE_WIFI(source), result, &error);

    ScanResult *scan = g_new0(ScanResult, 1);
    scan->app = app;

    if (!success) {
        scan->scan_error = g_strdup_printf(
            "Wi-Fi scan request failed: %s",
            error ? error->message : "unknown NetworkManager error");
        g_clear_error(&error);
    }

    /*
     * NetworkManager can report scan completion just before its updated
     * AccessPoints property reaches the client. Briefly wait for that
     * property update before building the list.
     */
    g_timeout_add(1200, show_network_list_delayed, scan);
}

static void
network_button_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    App *app = user_data;

    if (!app->wifi_device) {
        set_network_status(app, "No Wi-Fi adapter detected");
        return;
    }

    if (!nm_client_wireless_get_enabled(app->nm_client)) {
        set_network_status(app, "Turn Wi-Fi on before scanning");
        return;
    }

    set_network_status(app, "Scanning for Wi-Fi networks…");
    nm_device_wifi_request_scan_async(
        app->wifi_device, NULL, show_network_list_after_scan, app);
}

static void
on_more_settings_clicked(GtkButton *button, gpointer user_data)
{
    (void)button;
    (void)user_data;
    GError *error = NULL;

    if (!g_spawn_command_line_async("cinnamon-settings", &error)) {
        g_warning("Could not open System Settings: %s", error->message);
        g_clear_error(&error);
    }
}

int
main(int argc, char **argv)
{
    App app = {0};
    GError *error = NULL;

    gtk_init(&argc, &argv);

    GtkSettings *settings = gtk_settings_get_default();
    if (settings)
        g_object_set(settings, "gtk-application-prefer-dark-theme", TRUE, NULL);

    app.builder = gtk_builder_new();
    if (!gtk_builder_add_from_file(app.builder, UI_FILE, &error)) {
        g_printerr("Failed to load %s: %s\n", UI_FILE, error->message);
        g_clear_error(&error);
        g_object_unref(app.builder);
        return 1;
    }

    GtkWidget *window = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "control_center_window"));
    app.wifi_toggle = GTK_TOGGLE_BUTTON(
        gtk_builder_get_object(app.builder, "wifi_toggle"));
gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(app.wifi_toggle)), "quick-toggle");
    app.network_status = GTK_LABEL(
        gtk_builder_get_object(app.builder, "network_status"));
    GtkWidget *network_box = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "network_box"));
    app.volume_adjustment = GTK_ADJUSTMENT(
        gtk_builder_get_object(app.builder, "volume_adjustment"));
    app.brightness_adjustment = GTK_ADJUSTMENT(
        gtk_builder_get_object(app.builder, "brightness_adjustment"));
    app.bluetooth_toggle = GTK_TOGGLE_BUTTON(
        gtk_builder_get_object(app.builder, "bluetooth_toggle"));
gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(app.bluetooth_toggle)), "quick-toggle");
    app.airplane_toggle = GTK_TOGGLE_BUTTON(
        gtk_builder_get_object(app.builder, "airplane_toggle"));
gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(app.airplane_toggle)), "quick-toggle");
    app.dnd_toggle = GTK_TOGGLE_BUTTON(
        gtk_builder_get_object(app.builder, "dnd_toggle"));
gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(app.dnd_toggle)), "quick-toggle");
    if (app.dnd_toggle)
        gtk_button_set_label(GTK_BUTTON(app.dnd_toggle), "Mute");

    /* Remove Night Light and move Notifications into its grid position. */
    GtkWidget *night_light = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "night_light_toggle"));
    if (night_light) {
        GtkWidget *parent = gtk_widget_get_parent(night_light);
        if (parent && app.notifications_toggle &&
            GTK_IS_GRID(parent)) {
            gint night_left = 0, night_top = 0;
            gint notification_left = 0, notification_top = 0;

            gtk_container_child_get(GTK_CONTAINER(parent), night_light,
                "left-attach", &night_left,
                "top-attach", &night_top, NULL);

            gtk_container_child_get(GTK_CONTAINER(parent),
                GTK_WIDGET(app.notifications_toggle),
                "left-attach", &notification_left,
                "top-attach", &notification_top, NULL);

            if (night_top == notification_top)
                gtk_container_child_set(GTK_CONTAINER(parent),
                    GTK_WIDGET(app.notifications_toggle),
                    "left-attach", night_left, NULL);
        }

        gtk_widget_destroy(night_light);
    }
    app.notifications_toggle = GTK_TOGGLE_BUTTON(
        gtk_builder_get_object(app.builder, "notifications_toggle"));
gtk_style_context_add_class(gtk_widget_get_style_context(GTK_WIDGET(app.notifications_toggle)), "quick-toggle");
    app.power_status = GTK_LABEL(
        gtk_builder_get_object(app.builder, "power_status"));
    app.power_icon = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "power_icon"));
    app.media_title = GTK_LABEL(
        gtk_builder_get_object(app.builder, "media_title"));
    app.media_artist = GTK_LABEL(
        gtk_builder_get_object(app.builder, "media_artist"));
    app.media_play_pause = GTK_BUTTON(
        gtk_builder_get_object(app.builder, "media_play_pause"));

    if (!window || !app.wifi_toggle || !app.network_status || !network_box) {
        g_printerr("The UI is missing a required Wi-Fi widget.\n");
        g_object_unref(app.builder);
        return 1;
    }

    if (!app.volume_adjustment || !app.brightness_adjustment) {
        g_printerr("The UI is missing the volume or brightness adjustment.\n");
        g_object_unref(app.builder);
        return 1;
    }

    load_css();

    app.networks_button = gtk_button_new_with_label("Networks…");
    gtk_widget_set_name(app.networks_button, "networks_button");
    gtk_box_pack_end(GTK_BOX(network_box), app.networks_button, FALSE, FALSE, 0);
    g_signal_connect(app.networks_button, "clicked",
                     G_CALLBACK(network_button_clicked), &app);

    g_signal_connect(app.wifi_toggle, "toggled",
                     G_CALLBACK(on_wifi_toggled), &app);

    init_sliders(&app);

    /* Quick settings bound to Cinnamon's GSettings (two-way). */
    bind_bool_setting(app.notifications_toggle,
                      "org.cinnamon.desktop.notifications",
                      "display-notifications", NULL, NULL);

    if (app.dnd_toggle) {
        gtk_toggle_button_set_active(
            app.dnd_toggle, read_system_muted());
        g_signal_connect(app.dnd_toggle, "toggled",
                         G_CALLBACK(on_mute_toggled), &app);
    }

    /* Bluetooth and airplane mode. */
    g_signal_connect(app.bluetooth_toggle, "toggled",
                     G_CALLBACK(on_bluetooth_toggled), &app);
    g_signal_connect(app.airplane_toggle, "toggled",
                     G_CALLBACK(on_airplane_toggled), &app);

    /* Media buttons (MPRIS). */
    GtkWidget *media_previous = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "media_previous"));
    GtkWidget *media_next = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "media_next"));
    if (media_previous)
        g_signal_connect(media_previous, "clicked",
                         G_CALLBACK(on_media_previous_clicked), &app);
    if (app.media_play_pause)
        g_signal_connect(app.media_play_pause, "clicked",
                         G_CALLBACK(on_media_play_pause_clicked), &app);
    if (media_next)
        g_signal_connect(media_next, "clicked",
                         G_CALLBACK(on_media_next_clicked), &app);
    if (app.media_title)
        gtk_label_set_ellipsize(app.media_title, PANGO_ELLIPSIZE_END);
    if (app.media_artist)
        gtk_label_set_ellipsize(app.media_artist, PANGO_ELLIPSIZE_END);

    /* Session D-Bus: media player state and power status. */
    GError *bus_error = NULL;
    app.session_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &bus_error);
    if (!app.session_bus) {
        g_warning("No D-Bus session bus: %s",
                  bus_error ? bus_error->message : "unknown error");
        g_clear_error(&bus_error);
    }

    /* These fire once the GTK main loop is running, so they also work
     * when NetworkManager is unavailable (the early-return path below). */
    if (app.session_bus) {
        media_refresh(&app);
        app.media_tick_source = g_timeout_add_seconds(3, media_tick, &app);
        refresh_power_status(&app);
        app.power_tick_source = g_timeout_add_seconds(60, power_tick, &app);
    }
    g_timeout_add(600, refresh_toggle_ui_idle, &app);

    GtkWidget *more_settings = GTK_WIDGET(
        gtk_builder_get_object(app.builder, "more_settings_button"));
    if (more_settings) {
        g_signal_connect(more_settings, "clicked",
                         G_CALLBACK(on_more_settings_clicked), NULL);
    }

    app.nm_client = nm_client_new(NULL, &error);
    if (!app.nm_client) {
        gchar *message = g_strdup_printf(
            "NetworkManager unavailable: %s",
            error ? error->message : "unknown error");
        set_network_status(&app, message);
        g_printerr("%s\n", message);
        g_free(message);
        g_clear_error(&error);
        gtk_widget_show_all(window);
        gtk_widget_set_sensitive(app.networks_button, FALSE);
        gtk_main();
        g_object_unref(app.builder);
        return 0;
    }

    g_signal_connect(app.nm_client, "notify::wireless-enabled",
                     G_CALLBACK(on_nm_changed), &app);
    g_signal_connect(app.nm_client, "notify::devices",
                     G_CALLBACK(on_nm_changed), &app);

    const GPtrArray *devices = nm_client_get_devices(app.nm_client);
    for (guint i = 0; devices && i < devices->len; i++) {
        NMDevice *device = g_ptr_array_index((GPtrArray *)devices, i);
        if (NM_IS_DEVICE_WIFI(device)) {
            g_signal_connect(device, "notify::state",
                             G_CALLBACK(on_nm_changed), &app);
        }
    }

    refresh_wifi_ui(&app);
    gtk_widget_show_all(window);
    gtk_main();

    g_clear_object(&app.nm_client);
    if (app.media_tick_source)
        g_source_remove(app.media_tick_source);
    if (app.power_tick_source)
        g_source_remove(app.power_tick_source);
    g_clear_pointer(&app.mpris_bus, g_free);
    g_clear_object(&app.session_bus);
    g_object_unref(app.builder);
    return 0;
}
