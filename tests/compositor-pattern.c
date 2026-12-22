/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Draw on one Wayland output and check the decoded Hestia P6 snapshot.
 *
 *   compositor-pattern OUTPUT       by connector name, or "hermes" for the
 *                                   first Hermes-KMS display
 *   compositor-pattern --check PPM
 *
 * Covers the output with a layer surface, or with a fullscreen window where the
 * compositor has no layer shell.
 */
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char colors[4][3] = {
	{ 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 0 }
};

static int check_snapshot(const char *path)
{
	static const char header[] = "P6\n1280 720\n255\n";
	char buf[sizeof(header) - 1];
	unsigned char row[1280][3];
	FILE *fp = fopen(path, "rb");
	int result = 1;

	if (!fp) {
		perror(path);
		return 1;
	}
	if (fread(buf, 1, sizeof(buf), fp) != sizeof(buf) ||
	    memcmp(buf, header, sizeof(buf))) {
		fprintf(stderr, "Expected a Hestia 1280x720 P6 snapshot\n");
		goto out;
	}
	for (int y = 0; y < 720; ++y) {
		if (fread(row, 1, sizeof(row), fp) != sizeof(row))
			goto out;
		if (y != 180 && y != 540)
			continue;
		for (int x = 320; x < 1280; x += 640) {
			int quadrant = (y >= 360) * 2 + (x >= 640);

			printf("pixel %d,%d = %u,%u,%u\n", x, y,
			       row[x][0], row[x][1], row[x][2]);
			/* Allow range conversion and lossy video coding. */
			for (int c = 0; c < 3; ++c)
				if (abs(row[x][c] - colors[quadrant][c]) > 40)
					goto out;
		}
	}
	result = 0;
out:
	fclose(fp);
	return result;
}

static void paint(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
	(void)area;
	(void)data;
	for (int i = 0; i < 4; ++i) {
		cairo_set_source_rgb(cr, colors[i][0] / 255., colors[i][1] / 255.,
				     colors[i][2] / 255.);
		cairo_rectangle(cr, (i % 2) * w / 2, (i / 2) * h / 2, w / 2, h / 2);
		cairo_fill(cr);
	}
	/* Damage every tick without touching the four sample points. */
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_rectangle(cr, (g_get_monotonic_time() / 5000) % w, h / 2 - 12, 20, 24);
	cairo_fill(cr);
}

static gboolean tick(gpointer area)
{
	gtk_widget_queue_draw(area);
	return G_SOURCE_CONTINUE;
}

static gboolean matches(GdkMonitor *monitor, const char *name)
{
	const char *description = gdk_monitor_get_description(monitor);
	const char *model = gdk_monitor_get_model(monitor);

	if (strcmp(name, "hermes"))
		return !g_strcmp0(gdk_monitor_get_connector(monitor), name);
	return (description && strstr(description, "Hermes KMS")) ||
	       (model && strstr(model, "Hermes KMS"));
}

int main(int argc, char **argv)
{
	GListModel *monitors;

	if (argc == 3 && !strcmp(argv[1], "--check"))
		return check_snapshot(argv[2]);
	if (argc != 2)
		return 2;
	gtk_init();
	monitors = gdk_display_get_monitors(gdk_display_get_default());
	for (unsigned int i = 0; i < g_list_model_get_n_items(monitors); ++i) {
		g_autoptr(GdkMonitor) monitor = g_list_model_get_item(monitors, i);
		GtkWindow *window;
		GtkWidget *area;

		if (!matches(monitor, argv[1]))
			continue;
		window = GTK_WINDOW(gtk_window_new());
		if (gtk_layer_is_supported()) {
			gtk_layer_init_for_window(window);
			gtk_layer_set_monitor(window, monitor);
			gtk_layer_set_layer(window, GTK_LAYER_SHELL_LAYER_OVERLAY);
			gtk_layer_set_exclusive_zone(window, -1);
			for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; ++edge)
				gtk_layer_set_anchor(window, edge, TRUE);
		} else {
			gtk_window_fullscreen_on_monitor(window, monitor);
		}
		area = gtk_drawing_area_new();
		gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), paint, NULL, NULL);
		gtk_window_set_child(window, area);
		gtk_window_present(window);
		g_timeout_add(40, tick, area);
		g_print("pattern on %s, %s\n", gdk_monitor_get_connector(monitor),
			gtk_layer_is_supported() ? "layer surface" : "fullscreen");
		g_main_loop_run(g_main_loop_new(NULL, FALSE));
	}
	fprintf(stderr, "No such output: %s\n", argv[1]);
	return 1;
}
