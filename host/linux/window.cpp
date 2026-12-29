// GTK owns the widgets. All pairing, configuration and session decisions are in Rust.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <gtk/gtk.h>
#include <new>

namespace {
struct Window {
    GtkWidget *top = nullptr, *fixed = nullptr, *menu = nullptr;
    GtkWidget *controls[32]{};
    GObject *indicator = nullptr;
    void *library = nullptr;
    unsigned action = 0, close = 0;
    bool updating = false;
    char *input = nullptr;
    guint timer = 0;
    ~Window() {
        if (timer)
            g_source_remove(timer);
        if (indicator)
            g_object_unref(indicator);
        // GTK registers the indicator's GType for the process lifetime.
        g_free(input);
        if (top)
            gtk_widget_destroy(top);
        if (menu)
            g_object_unref(menu);
    }
    void connect(GtkWidget *w, const char *signal, unsigned id) {
        g_object_set_data(G_OBJECT(w), "epq-id", GUINT_TO_POINTER(id));
        g_signal_connect(w, signal, G_CALLBACK(+[](GtkWidget *widget, gpointer data) {
                             auto &win = *static_cast<Window *>(data);
                             if (!win.updating)
                                 win.action = GPOINTER_TO_UINT(
                                     g_object_get_data(G_OBJECT(widget), "epq-id"));
                         }),
                         this);
    }
    void add_menu(const char *label, unsigned id) {
        auto item = gtk_menu_item_new_with_label(label);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
        if (id)
            connect(item, "activate", id);
        else
            g_signal_connect_swapped(item, "activate", G_CALLBACK(gtk_window_present), top);
    }
    void tray() {
        library = dlopen("libayatana-appindicator3.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library)
            library = dlopen("libappindicator3.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library)
            return;
        auto create = reinterpret_cast<GObject *(*)(const char *, const char *, int)>(
            dlsym(library, "app_indicator_new"));
        auto set_menu = reinterpret_cast<void (*)(GObject *, GtkMenu *)>(
            dlsym(library, "app_indicator_set_menu"));
        auto set_status =
            reinterpret_cast<void (*)(GObject *, int)>(dlsym(library, "app_indicator_set_status"));
        if (!create || !set_status || !set_menu)
            return;
        indicator = create("evoparseq-host", "computer", 0);
        if (indicator) {
            set_menu(indicator, GTK_MENU(menu));
            set_status(indicator, 1);
        }
    }
};
} // namespace
extern "C" {
Window *epq_window(const char *title, int width, int height, unsigned quit) {
    if (!gtk_init_check(nullptr, nullptr))
        return nullptr;
    auto w = new (std::nothrow) Window;
    if (!w)
        return nullptr;
    w->close = quit;
    w->top = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(w->top), title);
    gtk_window_set_default_size(GTK_WINDOW(w->top), width, height);
    gtk_window_set_resizable(GTK_WINDOW(w->top), false);
    gtk_window_set_icon_name(GTK_WINDOW(w->top), "computer");
    w->fixed = gtk_fixed_new();
    gtk_container_add(GTK_CONTAINER(w->top), w->fixed);
    w->menu = gtk_menu_new();
    g_object_ref_sink(w->menu);
    g_signal_connect(w->top, "delete-event",
                     G_CALLBACK(+[](GtkWidget *, GdkEvent *, gpointer data) -> gboolean {
                         auto w = static_cast<Window *>(data);
                         w->action = w->close;
                         return TRUE;
                     }),
                     w);
    auto css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(
        css, "* {font-size: 13px;} button,checkbutton {min-height:0;padding: 1px 5px;}", -1,
        nullptr);
    gtk_style_context_add_provider_for_screen(gtk_widget_get_screen(w->top),
                                              GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    return w;
}
void epq_window_free(Window *w) { delete w; }
void epq_control(Window *w, unsigned id, unsigned kind, const char *text, int x, int y, int width,
                 int height) {
    if (id >= G_N_ELEMENTS(w->controls))
        return;
    GtkWidget *widget = nullptr, *outer = nullptr;
    switch (kind) {
    case 0:
        widget = gtk_label_new(text);
        gtk_label_set_xalign(GTK_LABEL(widget), 0);
        gtk_label_set_line_wrap(GTK_LABEL(widget), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(widget), 88);
        break;
    case 1:
    case 2: {
        outer = gtk_scrolled_window_new(nullptr, nullptr);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(outer), GTK_POLICY_NEVER,
                                       GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(outer), GTK_SHADOW_IN);
        widget = gtk_text_view_new();
        gtk_text_view_set_editable(GTK_TEXT_VIEW(widget), kind == 2);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(widget), GTK_WRAP_CHAR);
        gtk_container_add(GTK_CONTAINER(outer), widget);
        break;
    }
    case 3:
        widget = gtk_button_new_with_label(text);
        w->connect(widget, "clicked", id);
        break;
    case 4:
        widget = gtk_check_button_new_with_label(text);
        w->connect(widget, "toggled", id);
        break;
    case 5:
        w->add_menu(text, id);
        return;
    default:
        return;
    }
    if (!outer)
        outer = widget;
    w->controls[id] = widget;
    gtk_widget_set_size_request(outer, width, height);
    gtk_fixed_put(GTK_FIXED(w->fixed), outer, x, y);
}
void epq_set(Window *w, unsigned id, const char *text, bool enabled, bool checked) {
    if (id >= G_N_ELEMENTS(w->controls) || !w->controls[id])
        return;
    auto c = w->controls[id];
    w->updating = true;
    gtk_widget_set_sensitive(c, enabled);
    if (GTK_IS_LABEL(c))
        gtk_label_set_text(GTK_LABEL(c), text);
    if (GTK_IS_TEXT_VIEW(c))
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(c)), text, -1);
    if (GTK_IS_TOGGLE_BUTTON(c))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c), checked);
    w->updating = false;
}
const char *epq_text(Window *w, unsigned id) {
    if (id >= G_N_ELEMENTS(w->controls) || !GTK_IS_TEXT_VIEW(w->controls[id]))
        return nullptr;
    auto b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w->controls[id]));
    if (gtk_text_buffer_get_char_count(b) > 4096)
        return nullptr;
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(b, &start, &end);
    g_free(w->input);
    w->input = gtk_text_buffer_get_text(b, &start, &end, TRUE);
    return w->input;
}
bool epq_checked(Window *w, unsigned id) {
    return id < G_N_ELEMENTS(w->controls) && GTK_IS_TOGGLE_BUTTON(w->controls[id]) &&
           gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(w->controls[id]));
}
void epq_show(Window *w) {
    gtk_widget_show_all(w->top);
    gtk_widget_show_all(w->menu);
    w->tray();
    w->timer = g_timeout_add(400, [](gpointer) -> gboolean { return TRUE; }, nullptr);
}
unsigned epq_event(Window *w) {
    w->action = 0;
    g_main_context_iteration(nullptr, TRUE);
    return w->action;
}
void epq_copy(const char *key) {
    auto clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(clipboard, key, -1);
}
void epq_dialog(Window *w, const char *text) {
    auto dialog = gtk_message_dialog_new(GTK_WINDOW(w->top), GTK_DIALOG_MODAL, GTK_MESSAGE_INFO,
                                         GTK_BUTTONS_CLOSE, "%s", text);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}
void epq_qr(Window *w, const char *hint, const uint32_t *runs, size_t count, unsigned side) {
    if (side < 1 || side > 440)
        return;
    int scale = 440 / side;
    int pixels = side * scale;
    auto surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, pixels, pixels);
    auto ctx = cairo_create(surface);
    cairo_set_source_rgb(ctx, 1, 1, 1);
    cairo_paint(ctx);
    cairo_set_source_rgb(ctx, 0, 0, 0);
    for (size_t i = 0; i < count; i++) {
        cairo_rectangle(ctx, runs[i * 3] * scale, runs[i * 3 + 1] * scale, runs[i * 3 + 2] * scale,
                        scale);
    }
    cairo_fill(ctx);
    cairo_destroy(ctx);
    auto dialog =
        gtk_dialog_new_with_buttons("EvoParseq Host", GTK_WINDOW(w->top), GTK_DIALOG_MODAL, "Close",
                                    GTK_RESPONSE_CLOSE, nullptr);
    auto area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_add(GTK_CONTAINER(area), gtk_image_new_from_surface(surface));
    cairo_surface_destroy(surface);
    auto label = gtk_label_new(hint);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 52);
    gtk_container_add(GTK_CONTAINER(area), label);
    gtk_widget_show_all(dialog);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}
}
