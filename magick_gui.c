#include <ctype.h>
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #include <windows.h>
#else
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

enum {
    COL_INDEX = 0,
    COL_BASENAME,
    COL_FULLPATH,
    NUM_COLS
};

enum {
    TARGET_ROW = 0,
    TARGET_URI_LIST
};

typedef struct AppWidgets AppWidgets;

typedef struct {
    AppWidgets *app;
    const char *ext_lower;        /* ".png" atau ".pdf" */
    gboolean switch_to_mode_on_drop;
    gboolean target_pdf_mode;
    GtkWidget *container;
    GtkListStore *store;
    GtkWidget *tree;
    gboolean updating_numbers;
} FileListWidget;

typedef struct {
    FileListWidget *list;
} IdleRenumberCtx;

struct AppWidgets {
    GtkWidget *window;
    GtkWidget *rb_pdf_to_png;
    GtkWidget *rb_png_to_pdf;

    FileListWidget pdf_list;
    FileListWidget png_list;

    GtkWidget *entry_output;
    GtkWidget *spin_density;
    GtkWidget *spin_quality;
    GtkWidget *text_log;
};

/* Natural sort untuk urutan halaman/dokumen seperti hal-1, hal-2, hal-10 */
static int natural_strcmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            unsigned long na = 0, nb = 0;
            while (isdigit((unsigned char)*a)) {
                na = na * 10 + (unsigned long)(*a - '0');
                a++;
            }
            while (isdigit((unsigned char)*b)) {
                nb = nb * 10 + (unsigned long)(*b - '0');
                b++;
            }
            if (na != nb) return (na < nb) ? -1 : 1;
        } else {
            int ca = g_ascii_tolower(*a);
            int cb = g_ascii_tolower(*b);
            if (ca != cb) return (ca < cb) ? -1 : 1;
            a++;
            b++;
        }
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

static gint cmp_gslist_natural(gconstpointer a, gconstpointer b) {
    return natural_strcmp((const char *)a, (const char *)b);
}

static gboolean has_extension(const char *path, const char *ext_lower) {
    if (!path || !ext_lower) return FALSE;
    gchar *lower = g_ascii_strdown(path, -1);
    gboolean ok = g_str_has_suffix(lower, ext_lower);
    g_free(lower);
    return ok;
}

static void append_log(GtkTextView *tv, const char *msg) {
    GtkTextBuffer *buf = gtk_text_view_get_buffer(tv);
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buf, &end);
    gtk_text_buffer_insert(buf, &end, msg, -1);
    gtk_text_buffer_insert(buf, &end, "\n", -1);

    GtkTextMark *mark = gtk_text_buffer_create_mark(buf, NULL, &end, FALSE);
    gtk_text_view_scroll_mark_onscreen(tv, mark);
    gtk_text_buffer_delete_mark(buf, mark);
}

static gboolean is_pdf_to_png_mode(AppWidgets *app) {
    return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app->rb_pdf_to_png));
}

static guint store_count(GtkListStore *store) {
    GtkTreeModel *model = GTK_TREE_MODEL(store);
    GtkTreeIter iter;
    guint n = 0;
    gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
    while (valid) {
        n++;
        valid = gtk_tree_model_iter_next(model, &iter);
    }
    return n;
}

static void renumber_list(FileListWidget *fl) {
    if (!fl || !fl->store || fl->updating_numbers) return;

    fl->updating_numbers = TRUE;
    GtkTreeModel *model = GTK_TREE_MODEL(fl->store);
    GtkTreeIter iter;
    gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
    int idx = 1;

    while (valid) {
        gtk_list_store_set(fl->store, &iter, COL_INDEX, idx, -1);
        idx++;
        valid = gtk_tree_model_iter_next(model, &iter);
    }
    fl->updating_numbers = FALSE;
}

static gboolean renumber_idle_cb(gpointer user_data) {
    IdleRenumberCtx *ctx = (IdleRenumberCtx *)user_data;
    if (ctx && ctx->list) {
        renumber_list(ctx->list);
    }
    g_free(ctx);
    return G_SOURCE_REMOVE;
}

static void on_store_row_changed(GtkTreeModel *model, GtkTreePath *path,
                                 GtkTreeIter *iter, gpointer user_data) {
    (void)model;
    (void)path;
    (void)iter;
    renumber_list((FileListWidget *)user_data);
}

static void on_store_row_deleted(GtkTreeModel *model, GtkTreePath *path,
                                 gpointer user_data) {
    (void)model;
    (void)path;
    renumber_list((FileListWidget *)user_data);
}

static gboolean path_already_in_store(GtkListStore *store, const char *path) {
    GtkTreeIter iter;
    gboolean valid = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(store), &iter);
    while (valid) {
        gchar *existing = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(store), &iter, COL_FULLPATH, &existing, -1);
        gboolean same = (existing && g_strcmp0(existing, path) == 0);
        g_free(existing);
        if (same) return TRUE;
        valid = gtk_tree_model_iter_next(GTK_TREE_MODEL(store), &iter);
    }
    return FALSE;
}

static void add_file_if_new(FileListWidget *fl, const char *path, int *added_count) {
    if (!path || !g_file_test(path, G_FILE_TEST_EXISTS)) return;
    if (!has_extension(path, fl->ext_lower)) return;
    if (path_already_in_store(fl->store, path)) return;

    gchar *base = g_path_get_basename(path);
    GtkTreeIter iter;
    gtk_list_store_append(fl->store, &iter);
    gtk_list_store_set(fl->store, &iter,
                       COL_INDEX, 0,
                       COL_BASENAME, base,
                       COL_FULLPATH, path,
                       -1);
    g_free(base);
    if (added_count) (*added_count)++;
}

static void maybe_suggest_output(AppWidgets *app, FileListWidget *fl, const char *first_path) {
    if (!first_path) return;
    const char *cur_out = gtk_entry_get_text(GTK_ENTRY(app->entry_output));

    if (fl->target_pdf_mode) {
        guint total = store_count(fl->store);
        char *dir = g_path_get_dirname(first_path);
        gchar *suggested = NULL;
        if (total == 1) {
            char *base = g_path_get_basename(first_path);
            char *dot = strrchr(base, '.');
            if (dot) *dot = '\0';
            gchar *pattern = g_strdup_printf("%s-%%02d.png", base);
            suggested = g_build_filename(dir, pattern, NULL);
            g_free(pattern);
            g_free(base);
        } else {
            suggested = g_build_filename(dir, "output_png", NULL);
        }
        if (!cur_out || !*cur_out || g_str_has_suffix(cur_out, ".pdf")) {
            gtk_entry_set_text(GTK_ENTRY(app->entry_output), suggested);
        }
        g_free(suggested);
        g_free(dir);
    } else {
        if (!cur_out || !*cur_out || g_str_has_suffix(cur_out, ".png") || strchr(cur_out, '%')) {
            char *dir = g_path_get_dirname(first_path);
            gchar *suggested = g_build_filename(dir, "gabungan.pdf", NULL);
            gtk_entry_set_text(GTK_ENTRY(app->entry_output), suggested);
            g_free(suggested);
            g_free(dir);
        }
    }
}

static void sync_mode_ui(AppWidgets *app) {
    gboolean pdf_mode = is_pdf_to_png_mode(app);
    gtk_widget_set_visible(app->pdf_list.container, pdf_mode);
    gtk_widget_set_visible(app->png_list.container, !pdf_mode);

    const char *out_text = gtk_entry_get_text(GTK_ENTRY(app->entry_output));
    if (!out_text || !*out_text) {
        gtk_entry_set_text(GTK_ENTRY(app->entry_output),
                           pdf_mode ? "hasil-%02d.png" : "gabungan.pdf");
    }
}

static void on_mode_toggled(GtkToggleButton *btn, gpointer user_data) {
    (void)btn;
    sync_mode_ui((AppWidgets *)user_data);
}

static void on_list_add_files(GtkButton *btn, gpointer user_data) {
    (void)btn;
    FileListWidget *fl = (FileListWidget *)user_data;
    AppWidgets *app = fl->app;

    const char *title = fl->target_pdf_mode
        ? "Pilih File PDF (Bisa Lebih dari Satu)"
        : "Pilih File PNG (Bisa Lebih dari Satu)";

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        title,
        GTK_WINDOW(app->window),
        GTK_FILE_CHOOSER_ACTION_OPEN,
        "_Batal", GTK_RESPONSE_CANCEL,
        "_Tambah", GTK_RESPONSE_ACCEPT,
        NULL
    );
    gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dialog), TRUE);

    GtkFileFilter *filter = gtk_file_filter_new();
    if (fl->target_pdf_mode) {
        gtk_file_filter_set_name(filter, "PDF files (*.pdf)");
        gtk_file_filter_add_pattern(filter, "*.pdf");
    } else {
        gtk_file_filter_set_name(filter, "PNG files (*.png)");
        gtk_file_filter_add_pattern(filter, "*.png");
    }
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GSList *files = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dialog));
        files = g_slist_sort(files, cmp_gslist_natural);

        fl->updating_numbers = TRUE;
        int added = 0;
        for (GSList *l = files; l != NULL; l = l->next) {
            add_file_if_new(fl, (const char *)l->data, &added);
        }
        fl->updating_numbers = FALSE;
        renumber_list(fl);

        if (files) {
            maybe_suggest_output(app, fl, (const char *)files->data);
        }

        g_slist_free_full(files, g_free);

        g_autofree char *msg = g_strdup_printf("[INFO] %d file %s ditambahkan ke daftar.",
                                              added, fl->target_pdf_mode ? "PDF" : "PNG");
        append_log(GTK_TEXT_VIEW(app->text_log), msg);
    }
    gtk_widget_destroy(dialog);
}

static void on_list_move_up(GtkButton *btn, gpointer user_data) {
    (void)btn;
    FileListWidget *fl = (FileListWidget *)user_data;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(fl->tree));
    GtkTreeModel *model = GTK_TREE_MODEL(fl->store);
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    if (!rows) return;

    fl->updating_numbers = TRUE;
    GList *new_sels = NULL;

    for (GList *l = rows; l != NULL; l = l->next) {
        GtkTreePath *path = (GtkTreePath *)l->data;
        GtkTreeIter iter;
        if (!gtk_tree_model_get_iter(model, &iter, path)) continue;

        GtkTreePath *prev_path = gtk_tree_path_copy(path);
        if (gtk_tree_path_prev(prev_path)) {
            GtkTreeIter prev_iter;
            if (gtk_tree_model_get_iter(model, &prev_iter, prev_path)) {
                gtk_list_store_move_before(fl->store, &iter, &prev_iter);
                new_sels = g_list_append(new_sels, prev_path);
                continue;
            }
        }
        gtk_tree_path_free(prev_path);
        new_sels = g_list_append(new_sels, gtk_tree_path_copy(path));
    }

    gtk_tree_selection_unselect_all(sel);
    for (GList *l = new_sels; l != NULL; l = l->next) {
        gtk_tree_selection_select_path(sel, (GtkTreePath *)l->data);
    }

    fl->updating_numbers = FALSE;
    renumber_list(fl);

    g_list_free_full(new_sels, (GDestroyNotify)gtk_tree_path_free);
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
}

static void on_list_move_down(GtkButton *btn, gpointer user_data) {
    (void)btn;
    FileListWidget *fl = (FileListWidget *)user_data;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(fl->tree));
    GtkTreeModel *model = GTK_TREE_MODEL(fl->store);
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    if (!rows) return;

    fl->updating_numbers = TRUE;
    GList *rev = g_list_reverse(g_list_copy(rows));
    GList *new_sels = NULL;

    for (GList *l = rev; l != NULL; l = l->next) {
        GtkTreePath *path = (GtkTreePath *)l->data;
        GtkTreeIter iter;
        if (!gtk_tree_model_get_iter(model, &iter, path)) continue;

        GtkTreeIter next_iter = iter;
        if (gtk_tree_model_iter_next(model, &next_iter)) {
            gtk_list_store_move_after(fl->store, &iter, &next_iter);
            GtkTreePath *next_path = gtk_tree_path_copy(path);
            gtk_tree_path_next(next_path);
            new_sels = g_list_append(new_sels, next_path);
        } else {
            new_sels = g_list_append(new_sels, gtk_tree_path_copy(path));
        }
    }

    gtk_tree_selection_unselect_all(sel);
    for (GList *l = new_sels; l != NULL; l = l->next) {
        gtk_tree_selection_select_path(sel, (GtkTreePath *)l->data);
    }

    fl->updating_numbers = FALSE;
    renumber_list(fl);

    g_list_free_full(new_sels, (GDestroyNotify)gtk_tree_path_free);
    g_list_free(rev);
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
}

static void on_list_remove_selected(GtkButton *btn, gpointer user_data) {
    (void)btn;
    FileListWidget *fl = (FileListWidget *)user_data;
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(fl->tree));
    GtkTreeModel *model = GTK_TREE_MODEL(fl->store);
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &model);
    if (!rows) return;

    GList *refs = NULL;
    for (GList *l = rows; l != NULL; l = l->next) {
        GtkTreeRowReference *ref = gtk_tree_row_reference_new(model, (GtkTreePath *)l->data);
        refs = g_list_append(refs, ref);
    }

    fl->updating_numbers = TRUE;
    for (GList *l = refs; l != NULL; l = l->next) {
        GtkTreeRowReference *ref = (GtkTreeRowReference *)l->data;
        GtkTreePath *path = gtk_tree_row_reference_get_path(ref);
        if (path) {
            GtkTreeIter iter;
            if (gtk_tree_model_get_iter(model, &iter, path)) {
                gtk_list_store_remove(fl->store, &iter);
            }
            gtk_tree_path_free(path);
        }
        gtk_tree_row_reference_free(ref);
    }
    fl->updating_numbers = FALSE;
    renumber_list(fl);

    g_list_free(refs);
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    append_log(GTK_TEXT_VIEW(fl->app->text_log), "[INFO] Item terpilih dihapus dari daftar.");
}

static void on_list_clear(GtkButton *btn, gpointer user_data) {
    (void)btn;
    FileListWidget *fl = (FileListWidget *)user_data;
    gtk_list_store_clear(fl->store);
    append_log(GTK_TEXT_VIEW(fl->app->text_log), "[INFO] Daftar dikosongkan.");
}

static void on_list_sort(GtkButton *btn, gpointer user_data) {
    (void)btn;
    FileListWidget *fl = (FileListWidget *)user_data;
    GtkTreeModel *model = GTK_TREE_MODEL(fl->store);
    GtkTreeIter iter;

    GPtrArray *items = g_ptr_array_new_with_free_func(g_free);
    gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
    while (valid) {
        gchar *path = NULL;
        gtk_tree_model_get(model, &iter, COL_FULLPATH, &path, -1);
        if (path) g_ptr_array_add(items, path);
        valid = gtk_tree_model_iter_next(model, &iter);
    }

    if (items->len <= 1) {
        g_ptr_array_free(items, TRUE);
        return;
    }

    for (guint i = 0; i < items->len; i++) {
        for (guint j = i + 1; j < items->len; j++) {
            const char *a = g_ptr_array_index(items, i);
            const char *b = g_ptr_array_index(items, j);
            if (natural_strcmp(a, b) > 0) {
                gpointer tmp = items->pdata[i];
                items->pdata[i] = items->pdata[j];
                items->pdata[j] = tmp;
            }
        }
    }

    fl->updating_numbers = TRUE;
    gtk_list_store_clear(fl->store);
    for (guint i = 0; i < items->len; i++) {
        const char *path = g_ptr_array_index(items, i);
        gchar *base = g_path_get_basename(path);
        GtkTreeIter new_iter;
        gtk_list_store_append(fl->store, &new_iter);
        gtk_list_store_set(fl->store, &new_iter,
                           COL_INDEX, (int)(i + 1),
                           COL_BASENAME, base,
                           COL_FULLPATH, path,
                           -1);
        g_free(base);
    }
    fl->updating_numbers = FALSE;

    g_ptr_array_free(items, TRUE);
    append_log(GTK_TEXT_VIEW(fl->app->text_log), "[INFO] Daftar diurutkan secara alami.");
}

static void on_list_drag_data_received(GtkWidget *widget,
                                       GdkDragContext *context,
                                       gint x, gint y,
                                       GtkSelectionData *data,
                                       guint info,
                                       guint time,
                                       gpointer user_data) {
    (void)widget;
    (void)x;
    (void)y;
    FileListWidget *fl = (FileListWidget *)user_data;
    AppWidgets *app = fl->app;

    if (info == TARGET_URI_LIST) {
        gchar **uris = gtk_selection_data_get_uris(data);
        if (!uris) {
            gtk_drag_finish(context, FALSE, FALSE, time);
            return;
        }

        GSList *paths = NULL;
        for (gchar **u = uris; *u != NULL; u++) {
            GError *err = NULL;
            gchar *path = g_filename_from_uri(*u, NULL, &err);
            if (err) {
                g_error_free(err);
                continue;
            }
            if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
                GDir *dir = g_dir_open(path, 0, NULL);
                if (dir) {
                    const gchar *entry;
                    while ((entry = g_dir_read_name(dir)) != NULL) {
                        gchar *full = g_build_filename(path, entry, NULL);
                        if (has_extension(full, fl->ext_lower)) {
                            paths = g_slist_prepend(paths, full);
                        } else {
                            g_free(full);
                        }
                    }
                    g_dir_close(dir);
                }
                g_free(path);
            } else {
                paths = g_slist_prepend(paths, path);
            }
        }
        g_strfreev(uris);

        paths = g_slist_sort(paths, cmp_gslist_natural);

        fl->updating_numbers = TRUE;
        int added = 0;
        const char *first_added = NULL;
        for (GSList *l = paths; l != NULL; l = l->next) {
            const char *p = (const char *)l->data;
            int before = added;
            add_file_if_new(fl, p, &added);
            if (added > before && !first_added) {
                first_added = p;
            }
        }
        fl->updating_numbers = FALSE;
        renumber_list(fl);

        if (added > 0) {
            if (fl->switch_to_mode_on_drop) {
                gtk_toggle_button_set_active(
                    GTK_TOGGLE_BUTTON(fl->target_pdf_mode ? app->rb_pdf_to_png : app->rb_png_to_pdf),
                    TRUE
                );
            }
            maybe_suggest_output(app, fl, first_added);
            g_autofree char *msg = g_strdup_printf("[DND] %d file %s ditambahkan ke daftar.",
                                                  added, fl->target_pdf_mode ? "PDF" : "PNG");
            append_log(GTK_TEXT_VIEW(app->text_log), msg);
        }

        g_slist_free_full(paths, g_free);
        gtk_drag_finish(context, added > 0, FALSE, time);
        return;
    }

    IdleRenumberCtx *ctx = g_new0(IdleRenumberCtx, 1);
    ctx->list = fl;
    g_idle_add(renumber_idle_cb, ctx);
    gtk_drag_finish(context, TRUE, FALSE, time);
}

static void init_file_list_widget(FileListWidget *fl,
                                  AppWidgets *app,
                                  const char *label_text,
                                  const char *add_btn_label,
                                  const char *ext_lower,
                                  gboolean target_pdf_mode) {
    fl->app = app;
    fl->ext_lower = ext_lower;
    fl->target_pdf_mode = target_pdf_mode;
    fl->switch_to_mode_on_drop = TRUE;
    fl->updating_numbers = FALSE;

    fl->container = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);

    GtkWidget *lbl = gtk_label_new(label_text);
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(fl->container), lbl, FALSE, FALSE, 0);

    fl->store = gtk_list_store_new(NUM_COLS, G_TYPE_INT, G_TYPE_STRING, G_TYPE_STRING);
    g_signal_connect(fl->store, "row-inserted", G_CALLBACK(on_store_row_changed), fl);
    g_signal_connect(fl->store, "row-deleted", G_CALLBACK(on_store_row_deleted), fl);

    fl->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(fl->store));
    gtk_tree_view_set_reorderable(GTK_TREE_VIEW(fl->tree), TRUE);

    GtkTargetEntry drop_targets[2] = {
        { "GTK_TREE_MODEL_ROW", GTK_TARGET_SAME_WIDGET, TARGET_ROW },
        { "text/uri-list", 0, TARGET_URI_LIST }
    };
    gtk_drag_dest_set(fl->tree,
                      GTK_DEST_DEFAULT_MOTION | GTK_DEST_DEFAULT_HIGHLIGHT,
                      drop_targets,
                      G_N_ELEMENTS(drop_targets),
                      GDK_ACTION_COPY | GDK_ACTION_MOVE);
    g_signal_connect(fl->tree, "drag-data-received",
                     G_CALLBACK(on_list_drag_data_received), fl);

    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(fl->tree));
    gtk_tree_selection_set_mode(sel, GTK_SELECTION_MULTIPLE);

    GtkCellRenderer *r_idx = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *col_idx = gtk_tree_view_column_new_with_attributes("#", r_idx, "text", COL_INDEX, NULL);
    gtk_tree_view_column_set_min_width(col_idx, 48);
    gtk_tree_view_append_column(GTK_TREE_VIEW(fl->tree), col_idx);

    GtkCellRenderer *r_base = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *col_base = gtk_tree_view_column_new_with_attributes("File", r_base, "text", COL_BASENAME, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(fl->tree), col_base);

    GtkCellRenderer *r_path = gtk_cell_renderer_text_new();
    GtkTreeViewColumn *col_path = gtk_tree_view_column_new_with_attributes("Path Lengkap", r_path, "text", COL_FULLPATH, NULL);
    gtk_tree_view_append_column(GTK_TREE_VIEW(fl->tree), col_path);

    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_container_add(GTK_CONTAINER(scroll), fl->tree);

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *btn_add = gtk_button_new_with_label(add_btn_label);
    GtkWidget *btn_up = gtk_button_new_with_label("Naik");
    GtkWidget *btn_down = gtk_button_new_with_label("Turun");
    GtkWidget *btn_sort = gtk_button_new_with_label("Urutkan Nama");
    GtkWidget *btn_del = gtk_button_new_with_label("Hapus Terpilih");
    GtkWidget *btn_clear = gtk_button_new_with_label("Kosongkan Daftar");

    g_signal_connect(btn_add, "clicked", G_CALLBACK(on_list_add_files), fl);
    g_signal_connect(btn_up, "clicked", G_CALLBACK(on_list_move_up), fl);
    g_signal_connect(btn_down, "clicked", G_CALLBACK(on_list_move_down), fl);
    g_signal_connect(btn_sort, "clicked", G_CALLBACK(on_list_sort), fl);
    g_signal_connect(btn_del, "clicked", G_CALLBACK(on_list_remove_selected), fl);
    g_signal_connect(btn_clear, "clicked", G_CALLBACK(on_list_clear), fl);

    gtk_box_pack_start(GTK_BOX(btns), btn_add, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btns), btn_up, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btns), btn_down, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btns), btn_sort, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btns), btn_del, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btns), btn_clear, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(fl->container), btns, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(fl->container), scroll, TRUE, TRUE, 0);
}

static void on_browse_output(GtkButton *btn, gpointer user_data) {
    (void)btn;
    AppWidgets *app = (AppWidgets *)user_data;
    gboolean pdf_mode = is_pdf_to_png_mode(app);
    guint pdf_total = store_count(app->pdf_list.store);

    GtkFileChooserAction action = (pdf_mode && pdf_total > 1)
        ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER
        : GTK_FILE_CHOOSER_ACTION_SAVE;

    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        (action == GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER) ? "Pilih Folder Output PNG" : "Simpan File Output",
        GTK_WINDOW(app->window),
        action,
        "_Batal", GTK_RESPONSE_CANCEL,
        "_Pilih", GTK_RESPONSE_ACCEPT,
        NULL
    );

    if (action == GTK_FILE_CHOOSER_ACTION_SAVE) {
        gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
        const char *current = gtk_entry_get_text(GTK_ENTRY(app->entry_output));
        gtk_file_chooser_set_current_name(
            GTK_FILE_CHOOSER(dialog),
            (current && *current) ? g_path_get_basename(current) : (pdf_mode ? "hasil-%02d.png" : "gabungan.pdf")
        );
    }

    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        char *filename = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        gtk_entry_set_text(GTK_ENTRY(app->entry_output), filename);
        g_free(filename);
    }
    gtk_widget_destroy(dialog);
}

static int run_magick_process(const GPtrArray *argv_arr, char *err_buf, size_t err_sz) {
#ifdef _WIN32
    GString *cmd = g_string_new("magick");
    for (guint i = 1; i < argv_arr->len - 1; i++) {
        const char *arg = g_ptr_array_index(argv_arr, i);
        g_string_append(cmd, " \"");
        for (const char *p = arg; *p; p++) {
            if (*p == '"') g_string_append(cmd, "\\\"");
            else g_string_append_c(cmd, *p);
        }
        g_string_append_c(cmd, '"');
    }

    glong wlen = 0;
    wchar_t *wcmd = g_utf8_to_utf16(cmd->str, -1, NULL, &wlen, NULL);
    g_string_free(cmd, TRUE);
    if (!wcmd) {
        g_snprintf(err_buf, err_sz, "Gagal konversi perintah ke UTF-16.");
        return -1;
    }

    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE hRead = NULL, hWrite = NULL;
    CreatePipe(&hRead, &hWrite, &sa, 0);
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE,
                              CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    g_free(wcmd);
    CloseHandle(hWrite);

    if (!ok) {
        g_snprintf(err_buf, err_sz, "Gagal menjalankan magick.exe (pastikan ImageMagick ada di PATH).");
        CloseHandle(hRead);
        return -1;
    }

    size_t used = 0;
    DWORD read_bytes = 0;
    char tmp[512];
    while (ReadFile(hRead, tmp, sizeof(tmp) - 1, &read_bytes, NULL) && read_bytes > 0) {
        tmp[read_bytes] = '\0';
        if (used + read_bytes < err_sz - 1) {
            memcpy(err_buf + used, tmp, read_bytes + 1);
            used += read_bytes;
        }
    }
    CloseHandle(hRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)exit_code;
#else
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        g_snprintf(err_buf, err_sz, "Gagal membuat pipe.");
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        g_snprintf(err_buf, err_sz, "Gagal fork proses.");
        return -1;
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        execvp("magick", (char *const *)argv_arr->pdata);
        _exit(127);
    }

    close(pipefd[1]);
    size_t used = 0;
    ssize_t n;
    char tmp[512];
    while ((n = read(pipefd[0], tmp, sizeof(tmp) - 1)) > 0) {
        tmp[n] = '\0';
        if (used + (size_t)n < err_sz - 1) {
            memcpy(err_buf + used, tmp, (size_t)n + 1);
            used += (size_t)n;
        }
    }
    close(pipefd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

static gchar *build_batch_png_output_path(const char *out_entry, const char *pdf_path) {
    char *base = g_path_get_basename(pdf_path);
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';

    gchar *result = NULL;
    if (g_file_test(out_entry, G_FILE_TEST_IS_DIR)) {
        gchar *pattern = g_strdup_printf("%s-%%02d.png", base);
        result = g_build_filename(out_entry, pattern, NULL);
        g_free(pattern);
    } else {
        char *dir = g_path_get_dirname(out_entry);
        char *out_base = g_path_get_basename(out_entry);
        gchar *pattern = strchr(out_base, '%')
            ? g_strdup_printf("%s-%s", base, out_base)
            : g_strdup_printf("%s-%%02d.png", base);
        result = g_build_filename(dir, pattern, NULL);
        g_free(pattern);
        g_free(out_base);
        g_free(dir);
    }
    g_free(base);
    return result;
}

static void on_convert(GtkButton *btn, gpointer user_data) {
    (void)btn;
    AppWidgets *app = (AppWidgets *)user_data;

    const char *out_path = gtk_entry_get_text(GTK_ENTRY(app->entry_output));
    if (!out_path || !*out_path) {
        append_log(GTK_TEXT_VIEW(app->text_log), "[ERR] Output wajib diisi.");
        return;
    }

    int density = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_density));
    int quality = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(app->spin_quality));
    gboolean pdf_mode = is_pdf_to_png_mode(app);

    char density_str[16], quality_str[16];
    g_snprintf(density_str, sizeof(density_str), "%d", density);
    g_snprintf(quality_str, sizeof(quality_str), "%d", quality);

    if (pdf_mode) {
        GtkTreeModel *model = GTK_TREE_MODEL(app->pdf_list.store);
        GtkTreeIter iter;
        gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
        if (!valid) {
            append_log(GTK_TEXT_VIEW(app->text_log), "[ERR] Daftar PDF masih kosong.");
            return;
        }

        guint total = store_count(app->pdf_list.store);
        int ok_count = 0, fail_count = 0;

        while (valid) {
            gchar *pdf_path = NULL;
            gtk_tree_model_get(model, &iter, COL_FULLPATH, &pdf_path, -1);
            if (pdf_path) {
                gchar *target_png = (total == 1 && !g_file_test(out_path, G_FILE_TEST_IS_DIR))
                    ? g_strdup(out_path)
                    : build_batch_png_output_path(out_path, pdf_path);

                if (g_file_test(out_path, G_FILE_TEST_IS_DIR)) {
                    g_mkdir_with_parents(out_path, 0755);
                } else {
                    char *parent = g_path_get_dirname(target_png);
                    g_mkdir_with_parents(parent, 0755);
                    g_free(parent);
                }

                GPtrArray *argv_arr = g_ptr_array_new();
                g_ptr_array_add(argv_arr, "magick");
                g_ptr_array_add(argv_arr, "-density");
                g_ptr_array_add(argv_arr, density_str);
                g_ptr_array_add(argv_arr, pdf_path);
                g_ptr_array_add(argv_arr, "-quality");
                g_ptr_array_add(argv_arr, quality_str);
                g_ptr_array_add(argv_arr, target_png);
                g_ptr_array_add(argv_arr, NULL);

                g_autofree char *preview = g_strdup_printf(
                    "Menjalankan: magick -density %s \"%s\" -quality %s \"%s\"",
                    density_str, pdf_path, quality_str, target_png
                );
                append_log(GTK_TEXT_VIEW(app->text_log), preview);

                char out_buf[4096] = {0};
                int rc = run_magick_process(argv_arr, out_buf, sizeof(out_buf));
                if (out_buf[0] != '\0') append_log(GTK_TEXT_VIEW(app->text_log), out_buf);

                if (rc == 0) ok_count++;
                else fail_count++;

                g_ptr_array_free(argv_arr, TRUE);
                g_free(target_png);
                g_free(pdf_path);
            }
            valid = gtk_tree_model_iter_next(model, &iter);
        }

        g_autofree char *summary = g_strdup_printf(
            "[DONE] PDF ke PNG: %d berhasil, %d gagal.", ok_count, fail_count
        );
        append_log(GTK_TEXT_VIEW(app->text_log), summary);
        return;
    }

    /* Mode PNG ke PDF (multi-file) */
    GtkTreeModel *model = GTK_TREE_MODEL(app->png_list.store);
    GtkTreeIter iter;
    gboolean valid = gtk_tree_model_get_iter_first(model, &iter);
    if (!valid) {
        append_log(GTK_TEXT_VIEW(app->text_log), "[ERR] Daftar PNG masih kosong.");
        return;
    }

    GPtrArray *argv_arr = g_ptr_array_new();
    GPtrArray *owned_paths = g_ptr_array_new_with_free_func(g_free);

    g_ptr_array_add(argv_arr, "magick");
    g_ptr_array_add(argv_arr, "-density");
    g_ptr_array_add(argv_arr, density_str);

    while (valid) {
        gchar *path = NULL;
        gtk_tree_model_get(model, &iter, COL_FULLPATH, &path, -1);
        if (path) {
            g_ptr_array_add(owned_paths, path);
            g_ptr_array_add(argv_arr, path);
        }
        valid = gtk_tree_model_iter_next(model, &iter);
    }

    g_ptr_array_add(argv_arr, "-quality");
    g_ptr_array_add(argv_arr, quality_str);
    g_ptr_array_add(argv_arr, (gpointer)out_path);
    g_ptr_array_add(argv_arr, NULL);

    GString *preview = g_string_new("Menjalankan: magick");
    for (guint i = 1; i < argv_arr->len - 1; i++) {
        g_string_append_printf(preview, " \"%s\"", (const char *)g_ptr_array_index(argv_arr, i));
    }
    append_log(GTK_TEXT_VIEW(app->text_log), preview->str);
    g_string_free(preview, TRUE);

    char out_buf[4096] = {0};
    int rc = run_magick_process(argv_arr, out_buf, sizeof(out_buf));
    if (out_buf[0] != '\0') append_log(GTK_TEXT_VIEW(app->text_log), out_buf);

    if (rc == 0) append_log(GTK_TEXT_VIEW(app->text_log), "[OK] Gabungan PNG ke PDF selesai.");
    else {
        g_autofree char *msg = g_strdup_printf("[ERR] Konversi gagal (kode %d).", rc);
        append_log(GTK_TEXT_VIEW(app->text_log), msg);
    }

    g_ptr_array_free(owned_paths, TRUE);
    g_ptr_array_free(argv_arr, TRUE);
}

int main(int argc, char *argv[]) {
    gtk_init(&argc, &argv);

    AppWidgets app = {0};
    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "Magick GUI (Batch PDF <-> Multi-PNG)");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 800, 600);
    gtk_container_set_border_width(GTK_CONTAINER(app.window), 12);
    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(app.window), root);

    /* Mode radio */
    GtkWidget *mode_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    app.rb_pdf_to_png = gtk_radio_button_new_with_label(NULL, "PDF ke PNG (Multi-file)");
    app.rb_png_to_pdf = gtk_radio_button_new_with_label_from_widget(
        GTK_RADIO_BUTTON(app.rb_pdf_to_png), "PNG ke PDF (Multi-file)"
    );
    g_signal_connect(app.rb_pdf_to_png, "toggled", G_CALLBACK(on_mode_toggled), &app);
    gtk_box_pack_start(GTK_BOX(mode_box), app.rb_pdf_to_png, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mode_box), app.rb_png_to_pdf, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), mode_box, FALSE, FALSE, 0);

    /* Daftar PDF (drag-and-drop & multi-file) */
    init_file_list_widget(&app.pdf_list, &app,
                          "Daftar Input PDF (Drag & Drop file/folder PDF atau ubah urutan):",
                          "Tambah PDF...", ".pdf", TRUE);
    gtk_box_pack_start(GTK_BOX(root), app.pdf_list.container, TRUE, TRUE, 0);

    /* Daftar PNG (drag-and-drop & multi-file) */
    init_file_list_widget(&app.png_list, &app,
                          "Daftar Input PNG (Drag & Drop file/folder PNG atau ubah urutan):",
                          "Tambah PNG...", ".png", FALSE);
    gtk_box_pack_start(GTK_BOX(root), app.png_list.container, TRUE, TRUE, 0);

    /* Output */
    GtkWidget *out_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app.entry_output = gtk_entry_new();
    GtkWidget *btn_out = gtk_button_new_with_label("Pilih Output...");
    g_signal_connect(btn_out, "clicked", G_CALLBACK(on_browse_output), &app);
    gtk_box_pack_start(GTK_BOX(out_box), gtk_label_new("Output:"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(out_box), app.entry_output, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(out_box), btn_out, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), out_box, FALSE, FALSE, 0);

    /* Density & Quality */
    GtkWidget *opts_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    app.spin_density = gtk_spin_button_new_with_range(72, 1200, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_density), 300);
    app.spin_quality = gtk_spin_button_new_with_range(1, 100, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(app.spin_quality), 100);
    gtk_box_pack_start(GTK_BOX(opts_box), gtk_label_new("Density (DPI):"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(opts_box), app.spin_density, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(opts_box), gtk_label_new("Quality:"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(opts_box), app.spin_quality, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), opts_box, FALSE, FALSE, 0);

    /* Tombol Konversi */
    GtkWidget *btn_convert = gtk_button_new_with_label("Konversi");
    g_signal_connect(btn_convert, "clicked", G_CALLBACK(on_convert), &app);
    gtk_box_pack_start(GTK_BOX(root), btn_convert, FALSE, FALSE, 0);

    /* Log */
    GtkWidget *log_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_size_request(log_scroll, -1, 120);
    app.text_log = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app.text_log), FALSE);
    gtk_container_add(GTK_CONTAINER(log_scroll), app.text_log);
    gtk_box_pack_start(GTK_BOX(root), log_scroll, FALSE, FALSE, 0);

    gtk_widget_show_all(app.window);
    sync_mode_ui(&app);
    gtk_main();
    return 0;
}
