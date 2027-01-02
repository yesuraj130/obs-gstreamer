/*
 * obs-gstreamer: Master Hardware Encoder Pipeline & Pub-Sub Subscriber Hub
 */

#include "gstreamer-master-pipeline.h"
#include "gstreamer-helper.h"
#include <obs-module.h>
#include <util/platform.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <media-io/audio-io.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#if HAVE_GST_D3D11
#include <d3d11.h>
#include <d3d10_1.h>
#include <gst/d3d11/gstd3d11memory.h>

#ifndef IID_ID3D10Multithread
static const GUID IID_ID3D10Multithread = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
#endif
#ifndef IID_ID3D11Multithread
static const GUID IID_ID3D11Multithread = { 0x03024be4, 0xc065, 0x4c45, { 0x80, 0x13, 0x0d, 0xb3, 0xd7, 0x73, 0x62, 0xc2 } };
#endif
#ifndef IID_IDXGIDevice
static const GUID IID_IDXGIDevice = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
#endif
#ifndef IID_IDXGIResource
static const GUID IID_IDXGIResource = { 0x035f3ab4, 0x482e, 0x4e50, { 0xb4, 0x1f, 0x8a, 0x7f, 0x8b, 0xd8, 0x96, 0x0b } };
#endif
#ifndef IID_ID3D11Texture2D
static const GUID IID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };
#endif
static const GUID gst_IID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };
#endif

#if HAVE_GST_GL
#include <gst/gl/gstglmemory.h>
#include <gst/gl/gstglsyncmeta.h>
#if HAVE_GST_GL_EGL
#include <EGL/egl.h>
#include <gst/gl/egl/gstgldisplay_egl.h>
#endif
#if HAVE_GST_GL_X11 && defined(__linux__)
#include <obs-nix-platform.h>
#include <gst/gl/x11/gstgldisplay_x11.h>
#endif
#endif

bool gst_master_pipeline_element_available(const char *factory_name)
{
	if (!factory_name || !factory_name[0]) return false;
	GstElementFactory *factory = gst_element_factory_find(factory_name);
	if (!factory) return false;
	gst_object_unref(factory);
	return true;
}

static bool obj_has_prop(GObjectClass *klass, const char *prop_name)
{
	return klass && prop_name && g_object_class_find_property(klass, prop_name) != NULL;
}

static bool obj_has_enum_nick(GObjectClass *klass, const char *prop_name, const char *nick)
{
	if (!klass || !prop_name || !nick) return false;
	GParamSpec *pspec = g_object_class_find_property(klass, prop_name);
	if (!pspec || !G_IS_PARAM_SPEC_ENUM(pspec)) return false;
	GEnumClass *enum_class = G_PARAM_SPEC_ENUM(pspec)->enum_class;
	return enum_class && g_enum_get_value_by_nick(enum_class, nick) != NULL;
}

static bool obj_has_int_value(GObjectClass *klass, const char *prop_name, int val)
{
	if (!klass || !prop_name) return false;
	GParamSpec *pspec = g_object_class_find_property(klass, prop_name);
	if (!pspec) return false;
	if (G_IS_PARAM_SPEC_INT(pspec))
	{
		GParamSpecInt *ispec = G_PARAM_SPEC_INT(pspec);
		return val >= ispec->minimum && val <= ispec->maximum;
	}
	if (G_IS_PARAM_SPEC_UINT(pspec))
	{
		GParamSpecUInt *uspec = G_PARAM_SPEC_UINT(pspec);
		return val >= 0 && (guint)val >= uspec->minimum && (guint)val <= uspec->maximum;
	}
	return false;
}

static bool caps_use_only_system_memory(const GstCapsFeatures *features)
{
	if (gst_caps_features_is_any(features))
		return false;

	for (guint i = 0; i < gst_caps_features_get_size(features); i++) {
		const char *feature = gst_caps_features_get_nth(features, i);
		if (g_str_has_prefix(feature, "memory:") &&
		    !g_str_equal(feature, GST_CAPS_FEATURE_MEMORY_SYSTEM_MEMORY))
			return false;
	}
	return true;
}

static bool validate_custom_master_appsrc(gst_master_pipeline_t *hub)
{
	if (!hub || !hub->appsrc)
		return false;

	GstCaps *caps = gst_app_src_get_caps(GST_APP_SRC(hub->appsrc));
	if (!caps || gst_caps_is_any(caps) || gst_caps_is_empty(caps)) {
		if (caps) gst_caps_unref(caps);
		GstPad *srcpad = gst_element_get_static_pad(hub->appsrc, "src");
		caps = srcpad ? gst_pad_query_caps(srcpad, NULL) : NULL;
		if (srcpad) gst_object_unref(srcpad);
	}

	bool valid = false;
	if (!caps || !gst_caps_is_fixed(caps) || gst_caps_get_size(caps) != 1)
		goto done;

	const GstStructure *structure = gst_caps_get_structure(caps, 0);
	const char *media_type = gst_structure_get_name(structure);
	const char *format = gst_structure_get_string(structure, "format");
	gint width = 0;
	gint height = 0;
	if (!g_str_equal(media_type, "video/x-raw") || !format ||
	    !gst_structure_get_int(structure, "width", &width) ||
	    !gst_structure_get_int(structure, "height", &height) ||
	    width < 0 || height < 0 ||
	    (guint)width != hub->width || (guint)height != hub->height)
		goto done;

	GstCapsFeatures *features = gst_caps_get_features(caps, 0);
	GstVideoFormat gst_format = gst_video_format_from_string(format);
	if (hub->gpu_input) {
#if HAVE_GST_D3D11
		if (hub->d3d11_device &&
		    gst_caps_features_contains(features, "memory:D3D11Memory") &&
		    (gst_format == GST_VIDEO_FORMAT_RGBA || gst_format == GST_VIDEO_FORMAT_BGRA)) {
			hub->appsrc_format = gst_format;
			hub->custom_d3d11_memory = true;
			valid = true;
			goto done;
		}
#endif
#if HAVE_GST_GL
		if (hub->gl_app_context &&
		    gst_caps_features_contains(features, GST_CAPS_FEATURE_MEMORY_GL_MEMORY) &&
		    gst_format == GST_VIDEO_FORMAT_RGBA) {
			hub->appsrc_format = GST_VIDEO_FORMAT_RGBA;
			hub->gl_rgb_pipeline = true;
			valid = true;
			goto done;
		}
#endif
	} else if (caps_use_only_system_memory(features) &&
		   (gst_format == GST_VIDEO_FORMAT_RGBA ||
		    (hub->requested_raw_format != GST_VIDEO_FORMAT_UNKNOWN &&
		     gst_format == hub->requested_raw_format))) {
		hub->appsrc_format = gst_format;
		valid = true;
	}

done:
	if (caps) gst_caps_unref(caps);
	if (!valid)
		blog(LOG_ERROR, "[obs-gstreamer-master] Custom master appsrc caps must explicitly match %ux%u video/x-raw and the selected CPU/D3D11/GL input memory and format",
			hub->width, hub->height);
	return valid;
}

#if HAVE_GST_D3D11 || HAVE_GST_GL
static bool encoder_supports_caps_feature(const char *factory_name, const char *feature_name)
{
	if (!factory_name || !factory_name[0] || !feature_name || !feature_name[0])
		return false;

	GstElementFactory *factory = gst_element_factory_find(factory_name);
	if (!factory)
		return false;

	bool supported = false;
	const GList *templates = gst_element_factory_get_static_pad_templates(factory);
	for (const GList *l = templates; l != NULL; l = l->next) {
		GstStaticPadTemplate *templ = (GstStaticPadTemplate *)l->data;
		if (templ->direction == GST_PAD_SINK) {
			GstCaps *caps = gst_static_pad_template_get_caps(templ);
			if (caps) {
				guint n_structs = gst_caps_get_size(caps);
				for (guint i = 0; i < n_structs; i++) {
					GstCapsFeatures *features = gst_caps_get_features(caps, i);
					if (features && gst_caps_features_contains(features, feature_name)) {
						supported = true;
						break;
					}
				}
				gst_caps_unref(caps);
			}
		}
		if (supported)
			break;
	}

	gst_object_unref(factory);
	return supported;
}
#endif

#if HAVE_GST_D3D11
static bool is_d3d11_memory_encoder(const char *name)
{
	if (!name || !name[0]) return false;

	/* Exclude Media Foundation from direct D3D11Memory input: on virtual machines/WARP,
	 * it advertises D3D11Memory statically but fails runtime MFT device binding. */
	if (g_str_has_prefix(name, "mf"))
		return false;

	/* Fast-path known hardware encoders that natively consume D3D11Memory */
	if (g_strcmp0(name, "nvd3d11h264enc") == 0 ||
	    g_strcmp0(name, "d3d11h264enc") == 0   ||
	    g_strcmp0(name, "qsvh264enc") == 0     ||
	    g_strcmp0(name, "amfh264enc") == 0)
		return true;

	/* Dynamic inspection for any custom or new encoder plugins */
#ifndef GST_CAPS_FEATURE_MEMORY_D3D11_MEMORY
#define GST_CAPS_FEATURE_MEMORY_D3D11_MEMORY "memory:D3D11Memory"
#endif
	return encoder_supports_caps_feature(name, GST_CAPS_FEATURE_MEMORY_D3D11_MEMORY);
}
#endif

#ifndef GST_CAPS_FEATURE_MEMORY_GL_MEMORY
#define GST_CAPS_FEATURE_MEMORY_GL_MEMORY "memory:GLMemory"
#endif

#if HAVE_GST_GL
static bool is_gl_memory_encoder(const char *name)
{
	if (!name || !name[0]) return false;

	/* Fast-path known hardware encoders that natively consume GLMemory */
	if (g_strcmp0(name, "nvh264enc") == 0 ||
	    g_strcmp0(name, "nvh265enc") == 0)
		return true;

	/* Dynamic inspection for any custom or new encoder plugins */
	return encoder_supports_caps_feature(name, GST_CAPS_FEATURE_MEMORY_GL_MEMORY);
}
#endif

static void log_gpu_and_encoder_capabilities_once(void)
{
	static gsize logged = 0;
	if (!g_once_init_enter(&logged)) return;

	obs_enter_graphics();
	int dev_type = gs_get_device_type();
	const char *dev_name = gs_get_device_name();
	obs_leave_graphics();

	const char *backend_str = (dev_type == GS_DEVICE_DIRECT3D_11) ? "Direct3D 11" :
	                          (dev_type == GS_DEVICE_OPENGL) ? "OpenGL" : "Unknown";

	static const char *const candidates[] = {
		"nvd3d11h264enc",
		"nvh264enc",
		"nvcudah264enc",
		"qsvh264enc",
		"amfh264enc",
		"vah264enc",
		"vaapih264enc",
		"v4l2h264enc",
		"mfh264enc",
		"vtenc_h264_hw",
		"x264enc",
		NULL
	};

	GString *found_list = g_string_new("");
	for (int i = 0; candidates[i] != NULL; i++)
	{
		if (gst_master_pipeline_element_available(candidates[i]))
		{
			if (found_list->len > 0) g_string_append(found_list, ", ");
			g_string_append(found_list, candidates[i]);
		}
	}

	blog(LOG_INFO, "[obs-gstreamer-master] GPU Backend: %s (Adapter: %s) | Available GStreamer H.264 encoders: [%s]",
		backend_str, dev_name ? dev_name : "Unknown",
		found_list->len > 0 ? found_list->str : "none");
	g_string_free(found_list, TRUE);

	g_once_init_leave(&logged, 1);
}

const char *gst_master_pipeline_select_encoder(const char *requested_encoder, const char *video_codec, bool gpu_input)
{
	log_gpu_and_encoder_capabilities_once();

	obs_enter_graphics();
	int dev_type = gs_get_device_type();
	const char *dev_name = gs_get_device_name();
	obs_leave_graphics();

	bool is_d3d11 = (dev_type == GS_DEVICE_DIRECT3D_11);
	bool is_h265 = video_codec && g_strcmp0(video_codec, "h265") == 0;

	/* 1. Handle explicit encoder selection with smart platform alias resolution */
	if (requested_encoder && requested_encoder[0] && g_strcmp0(requested_encoder, "auto") != 0)
	{
		if (gst_master_pipeline_element_available(requested_encoder))
			return requested_encoder;

		blog(LOG_WARNING, "[obs-gstreamer-master] Requested encoder '%s' is not available; probing best available encoder",
			requested_encoder);
	}

	/* 2. Auto-detect based on active OBS GPU vendor first */
	if (dev_name && dev_name[0])
	{
		if (g_strstr_len(dev_name, -1, "NVIDIA") || g_strstr_len(dev_name, -1, "GeForce") ||
		    g_strstr_len(dev_name, -1, "Quadro") || g_strstr_len(dev_name, -1, "RTX") ||
		    g_strstr_len(dev_name, -1, "GTX"))
		{
			if (is_h265)
			{
				if (is_d3d11 && gst_master_pipeline_element_available("nvd3d11h265enc"))
					return "nvd3d11h265enc";
				if (gst_master_pipeline_element_available("nvh265enc"))
					return "nvh265enc";
			}
			else
			{
				if (is_d3d11 && gst_master_pipeline_element_available("nvd3d11h264enc"))
					return "nvd3d11h264enc";
				if (gst_master_pipeline_element_available("nvh264enc"))
					return "nvh264enc";
				if (gst_master_pipeline_element_available("nvcudah264enc"))
					return "nvcudah264enc";
			}
		}
		else if (g_strstr_len(dev_name, -1, "Intel") || g_strstr_len(dev_name, -1, "Arc") ||
		         g_strstr_len(dev_name, -1, "Iris") || g_strstr_len(dev_name, -1, "UHD"))
		{
			if (is_h265)
			{
				if (gst_master_pipeline_element_available("qsvh265enc"))
					return "qsvh265enc";
				if (!is_d3d11 && gst_master_pipeline_element_available("vah265enc"))
					return "vah265enc";
			}
			else
			{
				if (gst_master_pipeline_element_available("qsvh264enc"))
					return "qsvh264enc";
				if (!is_d3d11 && gst_master_pipeline_element_available("vah264enc"))
					return "vah264enc";
				if (!is_d3d11 && gst_master_pipeline_element_available("vaapih264enc"))
					return "vaapih264enc";
			}
		}
		else if (g_strstr_len(dev_name, -1, "AMD") || g_strstr_len(dev_name, -1, "Radeon"))
		{
			if (is_h265)
			{
				if (gst_master_pipeline_element_available("amfh265enc"))
					return "amfh265enc";
				if (!is_d3d11 && gst_master_pipeline_element_available("vah265enc"))
					return "vah265enc";
			}
			else
			{
				if (gst_master_pipeline_element_available("amfh264enc"))
					return "amfh264enc";
				if (!is_d3d11 && gst_master_pipeline_element_available("vah264enc"))
					return "vah264enc";
			}
		}
	}

	/* 3. Probe all hardware encoders in platform priority order */
	if (is_d3d11)
	{
		static const char *const win_h264_priority[] = {
			"nvd3d11h264enc", "nvh264enc", "qsvh264enc", "amfh264enc", "mfh264enc", "x264enc", NULL
		};
		static const char *const win_h265_priority[] = {
			"nvd3d11h265enc", "nvh265enc", "qsvh265enc", "amfh265enc", "mfh265enc", "x265enc", "x264enc", NULL
		};
		const char *const *win_priority = is_h265 ? win_h265_priority : win_h264_priority;
		for (int i = 0; win_priority[i] != NULL; i++)
		{
			if (gst_master_pipeline_element_available(win_priority[i]))
				return win_priority[i];
		}
	}
	else
	{
		static const char *const nix_h264_priority[] = {
			"nvh264enc", "nvcudah264enc", "vah264enc", "vaapih264enc", "qsvh264enc", "v4l2h264enc", "vtenc_h264_hw", "x264enc", NULL
		};
		static const char *const nix_h265_priority[] = {
			"nvh265enc", "vah265enc", "qsvh265enc", "x265enc", "x264enc", NULL
		};
		const char *const *nix_priority = is_h265 ? nix_h265_priority : nix_h264_priority;
		for (int i = 0; nix_priority[i] != NULL; i++)
		{
			if (gst_master_pipeline_element_available(nix_priority[i]))
				return nix_priority[i];
		}
	}

	return is_h265 ? "x265enc" : "x264enc";
}

static gchar *build_encoder_element_str(const char *enc_name, int gop_size, int bitrate_kbps)
{
	if (!enc_name || !enc_name[0]) enc_name = "x264enc";

	GString *str = g_string_new(enc_name);

	if (g_strcmp0(enc_name, "x264enc") == 0)
	{
		g_string_append_printf(str,
			" tune=zerolatency sliced-threads=true speed-preset=ultrafast bframes=0 key-int-max=%d bitrate=%d",
			gop_size, bitrate_kbps);
		return g_string_free(str, FALSE);
	}

	if (g_strcmp0(enc_name, "x265enc") == 0)
	{
		g_string_append_printf(str,
			" tune=zerolatency speed-preset=ultrafast bframes=0 key-int-max=%d bitrate=%d",
			gop_size, bitrate_kbps);
		return g_string_free(str, FALSE);
	}

	/* Inspect hardware encoder GObjectClass once so gst_parse_launch never fails on missing props/enum nicks */
	GstElement *elem = gst_element_factory_make(enc_name, NULL);
	if (!elem)
		return g_string_free(str, FALSE);

	GObjectClass *klass = G_OBJECT_GET_CLASS(elem);

	if (obj_has_prop(klass, "gop-size"))
		g_string_append_printf(str, " gop-size=%d", gop_size);
	else if (obj_has_prop(klass, "keyframe-period"))
		g_string_append_printf(str, " keyframe-period=%d", gop_size);
	else if (obj_has_prop(klass, "key-int-max"))
		g_string_append_printf(str, " key-int-max=%d", gop_size);

	if (obj_has_prop(klass, "bitrate"))
		g_string_append_printf(str, " bitrate=%d", bitrate_kbps);

	if (obj_has_enum_nick(klass, "rate-control", "cbr"))
		g_string_append(str, " rate-control=cbr");
	else if (obj_has_enum_nick(klass, "rc-mode", "cbr"))
		g_string_append(str, " rc-mode=cbr");

	if (obj_has_prop(klass, "bframes"))
		g_string_append(str, " bframes=0");
	else if (obj_has_prop(klass, "b-frames"))
		g_string_append(str, " b-frames=0");
	else if (obj_has_prop(klass, "max-bframes"))
		g_string_append(str, " max-bframes=0");

	if (obj_has_prop(klass, "rc-lookahead"))
		g_string_append(str, " rc-lookahead=0");

	if (obj_has_prop(klass, "low-latency"))
		g_string_append(str, " low-latency=true");

	if (obj_has_prop(klass, "zerolatency"))
		g_string_append(str, " zerolatency=true");

	/* Force zero frame-buffering queue on Intel QSV (default async-depth=4 adds 4 frames of latency) */
	if (obj_has_int_value(klass, "async-depth", 1))
		g_string_append(str, " async-depth=1");

	/* Prefer ultra-low-latency tuning/preset on NVENC when enum nicks exist */
	if (g_str_has_prefix(enc_name, "nv"))
	{
		if (obj_has_enum_nick(klass, "tune", "ultra-low-latency"))
			g_string_append(str, " tune=ultra-low-latency");
		if (obj_has_enum_nick(klass, "preset", "low-latency-hp"))
			g_string_append(str, " preset=low-latency-hp");
		else if (obj_has_enum_nick(klass, "preset", "p1"))
			g_string_append(str, " preset=p1");
	}

	if (obj_has_prop(klass, "target-usage"))
		g_string_append(str, " target-usage=6");

	/* AMF encoders already have b-frames=0 and rc-lookahead=0 set above if supported;
	 * avoid forcing usage=ultra-low-latency as older AMD APUs (VCE 1/2/3) return
	 * AMF_NOT_SUPPORTED and fail caps negotiation (-4). */

	gst_object_unref(elem);
	return g_string_free(str, FALSE);
}

struct branch_error_task
{
	gst_master_pipeline_t *hub;
	gst_master_branch_t *branch;
	char *error_msg;
};

static gst_master_branch_t *find_owning_branch_locked(gst_master_pipeline_t *hub, GstObject *src)
{
	if (!hub || !hub->branches || !src)
		return NULL;

	GstObject *cur = gst_object_ref(src);
	gst_master_branch_t *found = NULL;

	while (cur)
	{
		for (guint i = 0; i < hub->branches->len; i++)
		{
			gst_master_branch_t *b = g_ptr_array_index(hub->branches, i);
			if (b && ((b->bin && GST_OBJECT(b->bin) == cur) ||
			          (b->aux_element && GST_OBJECT(b->aux_element) == cur)))
			{
				found = b;
				break;
			}
			if (b && b->extra_elements)
			{
				for (guint j = 0; j < b->extra_elements->len; j++)
				{
					GstObject *extra = GST_OBJECT(g_ptr_array_index(b->extra_elements, j));
					if (extra == cur)
					{
						found = b;
						break;
					}
				}
				if (found)
					break;
			}
		}
		if (found || (hub->pipe && cur == GST_OBJECT(hub->pipe)))
			break;
		GstObject *parent = gst_object_get_parent(cur);
		gst_object_unref(cur);
		cur = parent;
	}

	if (cur)
		gst_object_unref(cur);
	return found;
}

static gpointer branch_error_detach_thread(gpointer data)
{
	struct branch_error_task *task = (struct branch_error_task *)data;
	if (!task)
		return NULL;

	gst_master_pipeline_t *hub = task->hub;
	gst_master_branch_t *branch = task->branch;

	if (hub && branch)
	{
		/* Detach only this failing branch without touching master or neighboring branches */
		gst_master_branch_ref(branch);
		gst_master_pipeline_detach_branch(hub, branch);

		g_mutex_lock(&hub->branch_mutex);
		gst_master_branch_error_cb cb = branch->error_cb;
		gpointer ud = branch->error_user_data;
		g_mutex_unlock(&hub->branch_mutex);

		if (cb)
			cb(branch, task->error_msg ? task->error_msg : "branch error", ud);

		gst_master_branch_unref(branch);
	}

	g_free(task->error_msg);

	if (hub)
	{
		g_mutex_lock(&hub->error_task_mutex);
		if (hub->pending_error_tasks > 0)
			hub->pending_error_tasks--;
		if (hub->pending_error_tasks == 0)
			g_cond_broadcast(&hub->error_task_cond);
		g_mutex_unlock(&hub->error_task_mutex);
	}

	g_free(task);
	return NULL;
}

static GstBusSyncReply master_bus_sync_handler(GstBus *bus, GstMessage *msg, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	gst_master_pipeline_t *hub = (gst_master_pipeline_t *)user_data;
	if (!hub) return GST_BUS_PASS;

	if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_NEED_CONTEXT)
	{
		const gchar *context_type = NULL;
		if (!gst_message_parse_context_type(msg, &context_type) || !context_type)
			return GST_BUS_PASS;

#if HAVE_GST_D3D11
		if (hub->d3d11_device &&
		    (g_strcmp0(context_type, "gst.d3d11.device.handle") == 0 ||
		     g_strcmp0(context_type, "gst.d3d11.device") == 0))
		{
			GstContext *ctx = gst_context_new(context_type, TRUE);
			GstStructure *s = gst_context_writable_structure(ctx);
			gst_structure_set(s, "device", GST_TYPE_D3D11_DEVICE, hub->d3d11_device, NULL);
			gst_element_set_context(GST_ELEMENT(GST_MESSAGE_SRC(msg)), ctx);
			gst_context_unref(ctx);
			blog(LOG_INFO, "[obs-gstreamer-master] Shared OBS GstD3D11Device with element '%s' (%s)",
				GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)), context_type);
			return GST_BUS_DROP;
		}
#endif

#if HAVE_GST_GL
		if (hub->gl_display && g_strcmp0(context_type, GST_GL_DISPLAY_CONTEXT_TYPE) == 0)
		{
			GstContext *ctx = gst_context_new(GST_GL_DISPLAY_CONTEXT_TYPE, TRUE);
			gst_context_set_gl_display(ctx, hub->gl_display);
			gst_element_set_context(GST_ELEMENT(GST_MESSAGE_SRC(msg)), ctx);
			gst_context_unref(ctx);
			blog(LOG_INFO, "[obs-gstreamer-master] Shared OBS GstGLDisplay with element '%s'",
				GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)));
			return GST_BUS_DROP;
		}
		if (hub->gl_app_context && g_strcmp0(context_type, "gst.gl.app_context") == 0)
		{
			GstContext *ctx = gst_context_new("gst.gl.app_context", TRUE);
			GstStructure *s = gst_context_writable_structure(ctx);
			gst_structure_set(s, "context", GST_TYPE_GL_CONTEXT, hub->gl_app_context, NULL);
			gst_element_set_context(GST_ELEMENT(GST_MESSAGE_SRC(msg)), ctx);
			gst_context_unref(ctx);
			blog(LOG_INFO, "[obs-gstreamer-master] Shared OBS GstGLContext with element '%s'",
				GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)));
			return GST_BUS_DROP;
		}
#endif
	}

	if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR)
	{
		GError *err = NULL;
		gchar *debug_info = NULL;
		gst_message_parse_error(msg, &err, &debug_info);
		const char *src_name = GST_MESSAGE_SRC(msg) ? GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)) : "unknown";
		const char *err_text = (err && err->message) ? err->message : "unknown";

		/* Isolate errors originating inside an attached output branch bin */
		gst_master_branch_t *owner = NULL;
		bool already_handled = false;
		g_mutex_lock(&hub->branch_mutex);
		owner = find_owning_branch_locked(hub, GST_MESSAGE_SRC(msg));
		if (owner)
		{
			gst_master_branch_ref(owner);
			already_handled = owner->detaching || !g_atomic_int_compare_and_exchange(&owner->failed, 0, 1);
		}
		g_mutex_unlock(&hub->branch_mutex);

		/* gst-rtsp-server attaches appsrc_stream_* to receive optional client->server
		 * TCP interleaved input on a send-only mount; never let an unlinked/teardown
		 * error from it kill the master pipeline or the outgoing RTSP branch. */
		if (src_name && g_str_has_prefix(src_name, "appsrc_stream_"))
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] Ignoring non-fatal RTSP client-input error from '%s': %s (debug: %s)",
				src_name, err_text, debug_info ? debug_info : "none");
			if (owner) gst_master_branch_unref(owner);
			if (err) g_error_free(err);
			g_free(debug_info);
			return GST_BUS_DROP;
		}

		if (owner)
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Isolated error in branch '%s' (element '%s'): %s (debug: %s) — master pipeline unaffected",
				owner->name ? owner->name : "branch",
				src_name,
				err_text,
				debug_info ? debug_info : "none");

			if (!already_handled && !g_atomic_int_get(&hub->destroying))
			{
				struct branch_error_task *task = g_new0(struct branch_error_task, 1);
				task->hub = hub;
				task->branch = owner; /* transfers our ref */
				task->error_msg = g_strdup(err_text);

				g_mutex_lock(&hub->error_task_mutex);
				if (!g_atomic_int_get(&hub->destroying))
				{
					hub->pending_error_tasks++;
					GError *thread_err = NULL;
					GThread *t = g_thread_try_new("hub-branch-err", branch_error_detach_thread, task, &thread_err);
					if (t)
					{
						g_thread_unref(t);
						g_mutex_unlock(&hub->error_task_mutex);
					}
					else
					{
						hub->pending_error_tasks--;
						g_mutex_unlock(&hub->error_task_mutex);
						blog(LOG_ERROR, "[obs-gstreamer-master] Failed to create branch error detach thread: %s",
							(thread_err && thread_err->message) ? thread_err->message : "unknown");
						if (thread_err) g_error_free(thread_err);
						gst_master_branch_unref(owner);
						g_free(task->error_msg);
						g_free(task);
					}
				}
				else
				{
					g_mutex_unlock(&hub->error_task_mutex);
					gst_master_branch_unref(owner);
					g_free(task->error_msg);
					g_free(task);
				}
			}
			else
			{
				gst_master_branch_unref(owner);
			}

			if (err) g_error_free(err);
			g_free(debug_info);
			return GST_BUS_DROP;
		}

		/* Also protect master pipeline from transient dynamic gst-rtsp-server
		 * stream elements (appsink/multiudpsink/rtpfunnel/funnel) during teardown races. */
		if (src_name &&
		    (g_str_has_prefix(src_name, "appsink") ||
		     g_str_has_prefix(src_name, "multiudpsink") ||
		     g_str_has_prefix(src_name, "rtpfunnel") ||
		     g_str_has_prefix(src_name, "funnel")))
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] Ignoring unowned dynamic RTSP stream error from '%s': %s (debug: %s)",
				src_name, err_text, debug_info ? debug_info : "none");
			if (err) g_error_free(err);
			g_free(debug_info);
			return GST_BUS_DROP;
		}

		blog(LOG_ERROR, "[obs-gstreamer-master] Pipeline error from '%s': %s (debug: %s)",
			src_name,
			err_text,
			debug_info ? debug_info : "none");
		if (err) g_error_free(err);
		g_free(debug_info);
		g_atomic_int_set(&hub->pipeline_failed, 1);
	}
	else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS)
	{
		gst_master_branch_t *owner = NULL;
		g_mutex_lock(&hub->branch_mutex);
		owner = find_owning_branch_locked(hub, GST_MESSAGE_SRC(msg));
		if (owner)
			gst_master_branch_ref(owner);
		g_mutex_unlock(&hub->branch_mutex);

		if (owner)
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] Isolated EOS in branch '%s' (element '%s') — master pipeline unaffected",
				owner->name ? owner->name : "branch",
				GST_MESSAGE_SRC(msg) ? GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)) : "unknown");
			gst_master_branch_unref(owner);
			return GST_BUS_DROP;
		}
	}
	else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_WARNING)
	{
		GError *err = NULL;
		gchar *debug_info = NULL;
		gst_message_parse_warning(msg, &err, &debug_info);
		blog(LOG_WARNING, "[obs-gstreamer-master] Pipeline warning from '%s': %s (debug: %s)",
			GST_MESSAGE_SRC(msg) ? GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)) : "unknown",
			err ? err->message : "unknown",
			debug_info ? debug_info : "none");
		if (err) g_error_free(err);
		g_free(debug_info);
	}

	return GST_BUS_PASS;
}

#if HAVE_GST_D3D11
static bool init_obs_d3d11_device(gst_master_pipeline_t *hub)
{
	if (hub->d3d11_device) return true;

	obs_enter_graphics();
	int dev_type = gs_get_device_type();
	ID3D11Device *device = (dev_type == GS_DEVICE_DIRECT3D_11)
		? (ID3D11Device *)gs_get_device_obj()
		: NULL;
	if (device)
	{
		ID3D11DeviceContext *ctx = NULL;
		ID3D11Device_GetImmediateContext(device, &ctx);
		if (ctx)
		{
			ID3D10Multithread *multithread = NULL;
			HRESULT hr = ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D11Multithread, (void **)&multithread);
			if (FAILED(hr) || !multithread)
				hr = ID3D11DeviceContext_QueryInterface(ctx, &IID_ID3D10Multithread, (void **)&multithread);
			if (FAILED(hr) || !multithread)
				hr = ID3D11Device_QueryInterface(device, &IID_ID3D11Multithread, (void **)&multithread);
			if (FAILED(hr) || !multithread)
				hr = ID3D11Device_QueryInterface(device, &IID_ID3D10Multithread, (void **)&multithread);
			if (SUCCEEDED(hr) && multithread)
			{
				ID3D10Multithread_SetMultithreadProtected(multithread, TRUE);
				ID3D10Multithread_Release(multithread);
				blog(LOG_INFO, "[obs-gstreamer-master] Enabled Direct3D 11 multithread protection on OBS device/context");
			}
			else
			{
				blog(LOG_WARNING, "[obs-gstreamer-master] Failed to query ID3D10/11Multithread on device/context: 0x%08lx", (unsigned long)hr);
			}
			ID3D11DeviceContext_Release(ctx);
		}
#ifdef _WIN32
		/* Query physical DXGI adapter from OBS device to run GStreamer on its own isolated D3D11 context */
		IDXGIDevice *dxgi_dev = NULL;
		IDXGIAdapter *adapter = NULL;
		HRESULT hr_ad = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_dev);
		if (SUCCEEDED(hr_ad) && dxgi_dev)
		{
			IDXGIDevice_GetAdapter(dxgi_dev, &adapter);
			IDXGIDevice_Release(dxgi_dev);
		}

		HMODULE hD3D11 = GetModuleHandleW(L"d3d11.dll");
		if (!hD3D11) hD3D11 = LoadLibraryW(L"d3d11.dll");
		PFN_D3D11_CREATE_DEVICE pD3D11CreateDevice = hD3D11
			? (PFN_D3D11_CREATE_DEVICE)GetProcAddress(hD3D11, "D3D11CreateDevice")
			: NULL;

		ID3D11Device *gst_native_dev = NULL;
		ID3D11DeviceContext *gst_native_ctx = NULL;
		if (pD3D11CreateDevice && adapter)
		{
			HRESULT hr_create = pD3D11CreateDevice(
				adapter,
				D3D_DRIVER_TYPE_UNKNOWN,
				NULL,
				D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
				NULL, 0,
				D3D11_SDK_VERSION,
				&gst_native_dev,
				NULL,
				&gst_native_ctx);
			if (SUCCEEDED(hr_create) && gst_native_dev)
			{
				ID3D10Multithread *gst_mt = NULL;
				if (gst_native_ctx && (SUCCEEDED(ID3D11DeviceContext_QueryInterface(gst_native_ctx, &IID_ID3D11Multithread, (void **)&gst_mt)) ||
				                       SUCCEEDED(ID3D11DeviceContext_QueryInterface(gst_native_ctx, &IID_ID3D10Multithread, (void **)&gst_mt))))
				{
					ID3D10Multithread_SetMultithreadProtected(gst_mt, TRUE);
					ID3D10Multithread_Release(gst_mt);
				}
				if (gst_native_ctx) ID3D11DeviceContext_Release(gst_native_ctx);
				hub->d3d11_native_device = gst_native_dev;
				hub->d3d11_device = gst_d3d11_device_new_wrapped(gst_native_dev);
				blog(LOG_INFO, "[obs-gstreamer-master] Created dedicated GStreamer Direct3D 11 device on OBS GPU adapter (full context isolation)");
			}
			else
			{
				blog(LOG_WARNING, "[obs-gstreamer-master] D3D11CreateDevice for dedicated device returned 0x%08lx; falling back to wrapped OBS device", (unsigned long)hr_create);
			}
			IDXGIAdapter_Release(adapter);
		}
#endif
		if (!hub->d3d11_device)
		{
			hub->d3d11_device = gst_d3d11_device_new_wrapped(device);
			blog(LOG_INFO, "[obs-gstreamer-master] Wrapped OBS ID3D11Device for zero-copy D3D11Memory pipeline");
		}
	}
	obs_leave_graphics();

	if (!hub->d3d11_device)
	{
		blog(LOG_WARNING, "[obs-gstreamer-master] Unable to wrap OBS D3D11Device for zero-copy");
		return false;
	}

	return true;
}
#endif

#if HAVE_GST_GL
static bool init_obs_gl_context(gst_master_pipeline_t *hub)
{
	if (hub->gl_app_context && hub->gl_display) return true;

	obs_enter_graphics();
	if (gs_get_device_type() != GS_DEVICE_OPENGL)
	{
		obs_leave_graphics();
		return false;
	}

	GstGLPlatform platform = GST_GL_PLATFORM_EGL;
	guintptr gl_handle = gst_gl_context_get_current_gl_context(GST_GL_PLATFORM_EGL);
	if (!gl_handle)
	{
		platform = GST_GL_PLATFORM_GLX;
		gl_handle = gst_gl_context_get_current_gl_context(GST_GL_PLATFORM_GLX);
	}
	if (!gl_handle)
	{
		platform = GST_GL_PLATFORM_ANY;
		gl_handle = gst_gl_context_get_current_gl_context(GST_GL_PLATFORM_ANY);
	}

	if (!gl_handle)
	{
		obs_leave_graphics();
		blog(LOG_WARNING, "[obs-gstreamer-master] Could not query active OpenGL context handle from OBS");
		return false;
	}

	GstGLAPI gl_api = gst_gl_context_get_current_gl_api(platform, NULL, NULL);
	if (gl_api == GST_GL_API_NONE)
		gl_api = GST_GL_API_OPENGL3;

#if HAVE_GST_GL_EGL
	if (!hub->gl_display && platform == GST_GL_PLATFORM_EGL)
	{
		EGLDisplay egl_disp = eglGetCurrentDisplay();
		if (egl_disp != EGL_NO_DISPLAY)
			hub->gl_display = (GstGLDisplay *)gst_gl_display_egl_new_with_egl_display(egl_disp);
	}
#endif
#if HAVE_GST_GL_X11 && defined(__linux__)
	if (!hub->gl_display && platform == GST_GL_PLATFORM_GLX)
	{
		Display *x11_disp = (Display *)obs_get_nix_platform_display();
		if (x11_disp)
			hub->gl_display = (GstGLDisplay *)gst_gl_display_x11_new_with_display(x11_disp);
	}
#endif
	if (!hub->gl_display)
		hub->gl_display = gst_gl_display_new();

	hub->gl_app_context = gst_gl_context_new_wrapped(hub->gl_display, gl_handle, platform, gl_api);
	if (!hub->gl_app_context)
	{
		if (hub->gl_display)
		{
			gst_object_unref(hub->gl_display);
			hub->gl_display = NULL;
		}
		obs_leave_graphics();
		blog(LOG_WARNING, "[obs-gstreamer-master] Failed to wrap OBS OpenGL context into GstGLContext");
		return false;
	}

	GError *err = NULL;
	gst_gl_context_activate(hub->gl_app_context, TRUE);
	if (!gst_gl_context_fill_info(hub->gl_app_context, &err))
	{
		blog(LOG_WARNING, "[obs-gstreamer-master] gst_gl_context_fill_info warning: %s",
			err ? err->message : "unknown");
		g_clear_error(&err);
	}
	/* Unbind thread association before creating shared GStreamer GL context */
	gst_gl_context_activate(hub->gl_app_context, FALSE);

	obs_leave_graphics();

	if (!hub->gl_context)
	{
		gst_gl_display_lock(hub->gl_display);
		if (!gst_gl_display_create_context(hub->gl_display, hub->gl_app_context, &hub->gl_context, &err))
		{
			gst_gl_display_unlock(hub->gl_display);
			blog(LOG_WARNING, "[obs-gstreamer-master] Failed to create shared GstGLContext: %s",
				err ? err->message : "unknown");
			g_clear_error(&err);
			gst_object_unref(hub->gl_app_context);
			hub->gl_app_context = NULL;
			gst_object_unref(hub->gl_display);
			hub->gl_display = NULL;
			return false;
		}
		gst_gl_display_add_context(hub->gl_display, hub->gl_context);
		gst_gl_display_unlock(hub->gl_display);
	}

	blog(LOG_INFO, "[obs-gstreamer-master] Wrapped OBS OpenGL context (handle=%p, shared_ctx=%p, platform=%d, api=%d) for GstGLMemory pipeline",
		(void *)gl_handle, (void *)hub->gl_context, (int)platform, (int)gl_api);
	return true;
}
#endif

#if HAVE_GST_D3D11
static GstVideoFormat get_obs_compositing_format(void)
{
	enum gs_color_format gs_fmt = GS_UNKNOWN;
	obs_enter_graphics();
	gs_texture_t *main_tex = obs_get_main_texture();
	if (main_tex)
		gs_fmt = gs_texture_get_color_format(main_tex);
	int dev_type = gs_get_device_type();
	obs_leave_graphics();

	bool is_gl = (dev_type == GS_DEVICE_OPENGL);
#if defined(__linux__) || defined(__APPLE__)
	is_gl = true;
#endif

	switch (gs_fmt)
	{
	case GS_RGBA:
	case GS_RGBA_UNORM:
		return GST_VIDEO_FORMAT_RGBA;
	case GS_BGRA:
	case GS_BGRA_UNORM:
		/*
		 * On OpenGL (Linux/macOS), OBS allocates GL_RGBA8 textures where
		 * channel 0 is Red and channel 2 is Blue.
		 * If we pass GST_VIDEO_FORMAT_BGRA to GStreamer GLMemory,
		 * glcolorconvert swizzles .bgra and inverts Red and Blue.
		 * On Direct3D 11 (Windows), DXGI format is native BGRA.
		 */
		return is_gl ? GST_VIDEO_FORMAT_RGBA : GST_VIDEO_FORMAT_BGRA;
	case GS_BGRX:
		return is_gl ? GST_VIDEO_FORMAT_RGBx : GST_VIDEO_FORMAT_BGRx;
	case GS_R10G10B10A2:
		return GST_VIDEO_FORMAT_RGB10A2_LE;
	case GS_RGBA16F:
		return GST_VIDEO_FORMAT_RGBA64_LE;
	default:
		break;
	}

	/* Fallback based on backend device if main texture is not yet rendered */
	if (is_gl)
		return GST_VIDEO_FORMAT_RGBA;
	return GST_VIDEO_FORMAT_BGRA;
}
#endif

static void init_hub_colorimetry(gst_master_pipeline_t *hub)
{
	struct obs_video_info ovi;
	enum video_colorspace cs = VIDEO_CS_709;
	enum video_range_type range = VIDEO_RANGE_PARTIAL;
	if (obs_get_video_info(&ovi))
	{
		cs = ovi.colorspace;
		range = ovi.range;
	}

	GstVideoColorimetry colorimetry = {0};
	colorimetry.range = (range == VIDEO_RANGE_FULL)
		? GST_VIDEO_COLOR_RANGE_0_255
		: GST_VIDEO_COLOR_RANGE_16_235;
	if (cs == VIDEO_CS_601)
	{
		colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT601;
		colorimetry.transfer = GST_VIDEO_TRANSFER_BT601;
		colorimetry.primaries = GST_VIDEO_COLOR_PRIMARIES_SMPTE170M;
	}
	else if (cs == VIDEO_CS_2100_PQ)
	{
		colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT2020;
		colorimetry.transfer = GST_VIDEO_TRANSFER_SMPTE2084;
		colorimetry.primaries = GST_VIDEO_COLOR_PRIMARIES_BT2020;
	}
	else if (cs == VIDEO_CS_2100_HLG)
	{
		colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT2020;
		colorimetry.transfer = GST_VIDEO_TRANSFER_ARIB_STD_B67;
		colorimetry.primaries = GST_VIDEO_COLOR_PRIMARIES_BT2020;
	}
	else if (cs == VIDEO_CS_SRGB)
	{
		colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT709;
		colorimetry.transfer = GST_VIDEO_TRANSFER_SRGB;
		colorimetry.primaries = GST_VIDEO_COLOR_PRIMARIES_BT709;
	}
	else
	{
		colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT709;
		colorimetry.transfer = GST_VIDEO_TRANSFER_BT709;
		colorimetry.primaries = GST_VIDEO_COLOR_PRIMARIES_BT709;
	}

	g_free(hub->colorimetry_str);
	hub->colorimetry_str = gst_video_colorimetry_to_string(&colorimetry);
	if (!hub->colorimetry_str)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to serialize OBS video colorimetry");
		return;
	}
}

static GstElement *create_master_encoder_pipeline(gst_master_pipeline_t *hub, const char *custom_master_pipe, const char *encoder_type, int bitrate_kbps, int keyint_sec)
{
	gchar *pipe_desc = NULL;
#if HAVE_GST_GL
	hub->gl_rgb_pipeline = false;
#endif
	init_hub_colorimetry(hub);
	if (!hub->colorimetry_str)
		return NULL;

	if (custom_master_pipe && custom_master_pipe[0])
	{
#if HAVE_GST_GL
		hub->gl_rgb_pipeline = hub->gpu_input && hub->gl_app_context &&
			strstr(custom_master_pipe, "memory:GLMemory") != NULL &&
			strstr(custom_master_pipe, "glcolorconvert") != NULL &&
			strstr(custom_master_pipe, "format=RGBA") != NULL;
		if (hub->gl_rgb_pipeline)
			hub->appsrc_format = GST_VIDEO_FORMAT_RGBA;
#endif
		if (!hub->gpu_input)
			hub->appsrc_format = (hub->requested_raw_format != GST_VIDEO_FORMAT_UNKNOWN)
				? hub->requested_raw_format
				: GST_VIDEO_FORMAT_RGBA;
		pipe_desc = g_strdup(custom_master_pipe);
	}
	else
	{
		int bitrate = bitrate_kbps > 0 ? bitrate_kbps : 4000;
		int keyint = keyint_sec > 0 ? keyint_sec : 1;
		int gop_size = keyint * (int)hub->fps_num / (int)hub->fps_den;
		if (gop_size < 15) gop_size = 30;

		const char *chosen_enc = hub->selected_encoder
			? hub->selected_encoder
			: gst_master_pipeline_select_encoder(encoder_type, hub->video_codec, hub->gpu_input);
		gchar *enc_str = build_encoder_element_str(chosen_enc, gop_size, bitrate);

		bool is_h265 = hub->video_codec && g_strcmp0(hub->video_codec, "h265") == 0;
		const char *parse_elem = is_h265 ? "h265parse config-interval=-1" : "h264parse config-interval=-1";
		const char *caps_elem = is_h265 ? "video/x-h265" : "video/x-h264";

#if HAVE_GST_D3D11
		if (hub->gpu_input && hub->d3d11_device && is_d3d11_memory_encoder(chosen_enc))
		{
			GstVideoFormat obs_fmt = get_obs_compositing_format();
			hub->appsrc_format = (obs_fmt == GST_VIDEO_FORMAT_RGBA) ? GST_VIDEO_FORMAT_RGBA : GST_VIDEO_FORMAT_BGRA;
			pipe_desc = g_strdup_printf(
				"appsrc name=hub_appsrc is-live=true format=GST_FORMAT_TIME do-timestamp=false min-latency=0 max-latency=0 "
				"max-buffers=1 leaky-type=downstream "
				"caps=\"video/x-raw(memory:D3D11Memory), width=%u, height=%u, "
				"format=%s, framerate=%u/%u, colorimetry=%s\" ! "
				"d3d11convert ! video/x-raw(memory:D3D11Memory), format=NV12, colorimetry=%s ! "
				"%s ! %s ! "
				"%s, stream-format=byte-stream, alignment=au ! "
				"appsink name=hub_appsink sync=false emit-signals=false leaky-type=downstream max-buffers=4",
				hub->width, hub->height,
				gst_video_format_to_string(hub->appsrc_format),
				hub->fps_num, hub->fps_den, hub->colorimetry_str,
				hub->colorimetry_str,
				enc_str, parse_elem, caps_elem);
			g_free(enc_str);
			goto launch_pipeline;
		}
#endif

#if HAVE_GST_GL
		if (hub->gpu_input && hub->gl_app_context && hub->gl_context &&
		    is_gl_memory_encoder(chosen_enc) &&
		    gst_master_pipeline_element_available("glcolorconvert"))
		{
			hub->appsrc_format = GST_VIDEO_FORMAT_RGBA;
			hub->gl_rgb_pipeline = true;
			pipe_desc = g_strdup_printf(
				"appsrc name=hub_appsrc is-live=true format=GST_FORMAT_TIME do-timestamp=false min-latency=0 max-latency=0 "
				"max-buffers=1 leaky-type=downstream "
				"caps=\"video/x-raw(memory:GLMemory), width=%u, height=%u, "
				"format=RGBA, framerate=%u/%u, texture-target=2D, colorimetry=%s\" ! "
				"glcolorconvert ! video/x-raw(memory:GLMemory), format=NV12, texture-target=2D, colorimetry=%s ! "
				"%s ! %s ! "
				"%s, stream-format=byte-stream, alignment=au ! "
				"appsink name=hub_appsink sync=false emit-signals=false leaky-type=downstream max-buffers=4",
				hub->width, hub->height, hub->fps_num, hub->fps_den, hub->colorimetry_str,
				hub->colorimetry_str, enc_str, parse_elem, caps_elem);
			g_free(enc_str);
			goto launch_pipeline;
		}
#endif

		hub->appsrc_format = (hub->requested_raw_format != GST_VIDEO_FORMAT_UNKNOWN)
			? hub->requested_raw_format
			: GST_VIDEO_FORMAT_RGBA;
		if (hub->appsrc_format == GST_VIDEO_FORMAT_NV12)
		{
			pipe_desc = g_strdup_printf(
				"appsrc name=hub_appsrc is-live=true format=GST_FORMAT_TIME do-timestamp=false min-latency=0 max-latency=0 "
				"max-buffers=1 leaky-type=downstream "
				"caps=\"video/x-raw, width=%u, height=%u, format=NV12, framerate=%u/%u, colorimetry=%s\" ! "
				"%s ! %s ! %s, stream-format=byte-stream, alignment=au ! "
				"appsink name=hub_appsink sync=false emit-signals=false leaky-type=downstream max-buffers=4",
				hub->width, hub->height, hub->fps_num, hub->fps_den, hub->colorimetry_str,
				enc_str, parse_elem, caps_elem);
		}
		else
		{
			pipe_desc = g_strdup_printf(
				"appsrc name=hub_appsrc is-live=true format=GST_FORMAT_TIME do-timestamp=false min-latency=0 max-latency=0 "
				"max-buffers=1 leaky-type=downstream "
				"caps=\"video/x-raw, width=%u, height=%u, format=%s, framerate=%u/%u, colorimetry=%s\" ! "
				"videoconvert ! video/x-raw, format=NV12, colorimetry=%s ! "
				"%s ! %s ! %s, stream-format=byte-stream, alignment=au ! "
				"appsink name=hub_appsink sync=false emit-signals=false leaky-type=downstream max-buffers=4",
				hub->width, hub->height, gst_video_format_to_string(hub->appsrc_format),
				hub->fps_num, hub->fps_den, hub->colorimetry_str, hub->colorimetry_str,
				enc_str, parse_elem, caps_elem);
		}

		g_free(enc_str);
	}

#if HAVE_GST_D3D11 || HAVE_GST_GL
launch_pipeline:
#endif
	blog(LOG_INFO, "[obs-gstreamer-master] Launching Master Hardware Encoder Pipeline (gpu_input=%s, encoder=%s, appsrc_format=%s): %s",
		hub->gpu_input ? "yes" : "no",
		hub->selected_encoder ? hub->selected_encoder : "custom",
		gst_video_format_to_string(hub->appsrc_format),
		pipe_desc);
	GError *error = NULL;
	GstElement *pipe = gstreamer_parse_launch_checked(pipe_desc, &error);
	g_free(pipe_desc);

	if (error)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to create master pipeline: %s", error->message);
		g_clear_error(&error);
		if (pipe) gst_object_unref(pipe);
		return NULL;
	}

	if (pipe)
	{
		if (hub->clock)
		{
			gst_pipeline_use_clock(GST_PIPELINE(pipe), hub->clock);
		}
		GstBus *bus = gst_element_get_bus(pipe);
		if (bus)
		{
			gst_bus_set_sync_handler(bus, master_bus_sync_handler, hub, NULL);
			gst_object_unref(bus);
		}
#if HAVE_GST_D3D11
		if (hub->d3d11_device)
		{
			GstContext *ctx = gst_context_new("gst.d3d11.device.handle", TRUE);
			GstStructure *s = gst_context_writable_structure(ctx);
			gst_structure_set(s, "device", GST_TYPE_D3D11_DEVICE, hub->d3d11_device, NULL);
			gst_element_set_context(pipe, ctx);
			gst_context_unref(ctx);

			GstContext *ctx2 = gst_context_new("gst.d3d11.device", TRUE);
			GstStructure *s2 = gst_context_writable_structure(ctx2);
			gst_structure_set(s2, "device", GST_TYPE_D3D11_DEVICE, hub->d3d11_device, NULL);
			gst_element_set_context(pipe, ctx2);
			gst_context_unref(ctx2);
		}
#endif
#if HAVE_GST_GL
		if (hub->gl_display)
		{
			GstContext *ctx = gst_context_new(GST_GL_DISPLAY_CONTEXT_TYPE, TRUE);
			gst_context_set_gl_display(ctx, hub->gl_display);
			gst_element_set_context(pipe, ctx);
			gst_context_unref(ctx);
		}
		if (hub->gl_app_context)
		{
			GstContext *ctx = gst_context_new("gst.gl.app_context", TRUE);
			GstStructure *s = gst_context_writable_structure(ctx);
			gst_structure_set(s, "context", GST_TYPE_GL_CONTEXT, hub->gl_app_context, NULL);
			gst_element_set_context(pipe, ctx);
			gst_context_unref(ctx);
		}
#endif
	}

	return pipe;
}

static GstClockTime compute_pipeline_pts(gst_master_pipeline_t *hub, uint64_t raw_obs_pts, uint64_t duration)
{
	if (!hub)
		return 0;

	bool anchored = (g_atomic_int_get(&hub->has_first_pts_atomic) != 0);
	GstState cur_state = GST_STATE_PLAYING;
	if (!anchored)
	{
		cur_state = GST_STATE_NULL;
		if (hub->pipe)
			gst_element_get_state(hub->pipe, &cur_state, NULL, 0);
	}

	GstClockTime running = hub->pipe
		? gst_element_get_current_running_time(hub->pipe)
		: GST_CLOCK_TIME_NONE;
	if (!GST_CLOCK_TIME_IS_VALID(running))
		running = 0;

	bool fire_startup_keyframe = false;
	g_mutex_lock(&hub->pts_mutex);
	if (raw_obs_pts > 0)
		hub->last_obs_video_ts_ns = raw_obs_pts;
	uint64_t out_pts = 0;

	if (!hub->has_first_pts)
	{
		/* Avoid anchoring to a stale base_time while PAUSED->PLAYING is still completing asynchronously */
		if (cur_state == GST_STATE_PLAYING)
		{
			hub->has_first_pts = true;
			g_atomic_int_set(&hub->has_first_pts_atomic, 1);
			hub->first_obs_pts = raw_obs_pts;
			hub->gst_base_running_time = running;
			out_pts = running;
			hub->last_pts = out_pts;
			if (g_atomic_int_compare_and_exchange(&hub->need_startup_keyframe, 1, 0))
				fire_startup_keyframe = true;
		}
		else
		{
			out_pts = running;
		}
	}
	else if (raw_obs_pts > 0 && raw_obs_pts >= hub->first_obs_pts)
	{
		out_pts = hub->gst_base_running_time + (raw_obs_pts - hub->first_obs_pts);
		if (out_pts < hub->last_pts)
		{
			/* Re-anchor monotonically if OBS timestamp jumped backwards */
			out_pts = (running > hub->last_pts) ? running : (hub->last_pts + duration);
			hub->first_obs_pts = raw_obs_pts;
			hub->gst_base_running_time = out_pts;
		}
		hub->last_pts = out_pts;
	}
	else
	{
		/* Missing or reset OBS timestamp: stay monotonic on the master clock */
		out_pts = (running > hub->last_pts) ? running : (hub->last_pts + duration);
		if (raw_obs_pts > 0)
		{
			hub->first_obs_pts = raw_obs_pts;
			hub->gst_base_running_time = out_pts;
		}
		hub->last_pts = out_pts;
	}

	g_mutex_unlock(&hub->pts_mutex);
	if (fire_startup_keyframe)
		gst_master_pipeline_request_keyframe(hub);
	return out_pts;
}

static GstPadProbeReturn branch_keyframe_gate_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	UNUSED_PARAMETER(pad);
	gst_master_branch_t *branch = (gst_master_branch_t *)user_data;
	if (!branch)
		return GST_PAD_PROBE_OK;

	if (!g_atomic_int_get(&branch->waiting_for_keyframe))
		return GST_PAD_PROBE_OK;

	GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
	if (!buf)
		return GST_PAD_PROBE_OK;

	if (GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT))
		return GST_PAD_PROBE_DROP;

	if (g_atomic_int_compare_and_exchange(&branch->waiting_for_keyframe, 1, 0))
	{
		blog(LOG_INFO, "[obs-gstreamer-master] Branch '%s' received its first keyframe on hub_tee",
			branch->name ? branch->name : "branch");
	}
	return GST_PAD_PROBE_OK;
}

#if HAVE_GST_D3D11
static void d3d11_texture_slot_release_notify(gpointer user_data)
{
	gst_d3d11_texture_slot_t *slot = (gst_d3d11_texture_slot_t *)user_data;
	if (slot)
	{
		g_atomic_int_set(&slot->in_use, 0);
	}
}

static void destroy_d3d11_texture_slot(gst_master_pipeline_t *hub)
{
	if (!hub) return;
	for (int i = 0; i < GST_MASTER_MAX_GPU_SLOTS; i++)
	{
		gst_d3d11_texture_slot_t *slot = &hub->d3d11_slots[i];
		if (slot->gst_texture)
		{
			ID3D11Texture2D_Release(slot->gst_texture);
			slot->gst_texture = NULL;
		}
		if (slot->texture)
		{
			ID3D11Texture2D_Release(slot->texture);
			slot->texture = NULL;
		}
		slot->shared_handle = NULL;
		g_atomic_int_set(&slot->in_use, 0);
	}
	if (hub->d3d11_allocator)
	{
		gst_object_unref(hub->d3d11_allocator);
		hub->d3d11_allocator = NULL;
	}
	hub->d3d11_info_valid = false;
	hub->d3d11_slot_count = 0;
	hub->d3d11_slot_cursor = 0;
	hub->d3d11_texture_ready = false;
}

static bool init_d3d11_texture_slot(gst_master_pipeline_t *hub)
{
	if (hub->d3d11_texture_ready) return true;
	if (!hub->d3d11_device && !init_obs_d3d11_device(hub)) return false;

	obs_enter_graphics();
	ID3D11Device *obs_device = (gs_get_device_type() == GS_DEVICE_DIRECT3D_11)
		? (ID3D11Device *)gs_get_device_obj()
		: NULL;
	obs_leave_graphics();
	if (!obs_device) return false;

	int target_slots = hub->gpu_buffer_slots;
	if (target_slots < 1) target_slots = GST_MASTER_DEFAULT_GPU_SLOTS;
	if (target_slots > GST_MASTER_MAX_GPU_SLOTS) target_slots = GST_MASTER_MAX_GPU_SLOTS;

	DXGI_FORMAT tex_dxgi_format = (hub->appsrc_format == GST_VIDEO_FORMAT_RGBA)
		? DXGI_FORMAT_R8G8B8A8_UNORM
		: DXGI_FORMAT_B8G8R8A8_UNORM;

	D3D11_TEXTURE2D_DESC tex_desc = {0};
	tex_desc.Width = hub->width;
	tex_desc.Height = hub->height;
	tex_desc.MipLevels = 1;
	tex_desc.ArraySize = 1;
	tex_desc.Format = tex_dxgi_format;
	tex_desc.SampleDesc.Count = 1;
	tex_desc.Usage = D3D11_USAGE_DEFAULT;
	tex_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (hub->d3d11_native_device)
		tex_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

	int created = 0;
	for (int i = 0; i < target_slots; i++)
	{
		gst_d3d11_texture_slot_t *slot = &hub->d3d11_slots[i];
		HRESULT hr = ID3D11Device_CreateTexture2D(obs_device, &tex_desc, NULL, &slot->texture);
		if (FAILED(hr))
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to create D3D11 texture slot %d (format=%d): 0x%08lx",
				i, (int)tex_dxgi_format, (unsigned long)hr);
			break;
		}

		if (hub->d3d11_native_device)
		{
			IDXGIResource *dxgi_res = NULL;
			HRESULT hr_res = ID3D11Texture2D_QueryInterface(slot->texture, &IID_IDXGIResource, (void **)&dxgi_res);
			if (SUCCEEDED(hr_res) && dxgi_res)
			{
				IDXGIResource_GetSharedHandle(dxgi_res, &slot->shared_handle);
				IDXGIResource_Release(dxgi_res);
			}
			if (!slot->shared_handle)
			{
				blog(LOG_ERROR, "[obs-gstreamer-master] Failed to query shared handle for D3D11 texture slot %d (hr=0x%08lx)",
					i, (unsigned long)hr_res);
				ID3D11Texture2D_Release(slot->texture);
				slot->texture = NULL;
				break;
			}
			hr = ID3D11Device_OpenSharedResource(hub->d3d11_native_device, slot->shared_handle,
				&gst_IID_ID3D11Texture2D, (void **)&slot->gst_texture);
			if (FAILED(hr) || !slot->gst_texture)
			{
				blog(LOG_ERROR, "[obs-gstreamer-master] Failed to open shared texture slot %d on GStreamer device: 0x%08lx",
					i, (unsigned long)hr);
				slot->gst_texture = NULL;
				slot->shared_handle = NULL;
				ID3D11Texture2D_Release(slot->texture);
				slot->texture = NULL;
				break;
			}
		}
		else
		{
			slot->gst_texture = slot->texture;
			ID3D11Texture2D_AddRef(slot->gst_texture);
		}

		g_atomic_int_set(&slot->in_use, 0);
		created++;
	}

	if (created == 0)
	{
		destroy_d3d11_texture_slot(hub);
		return false;
	}

	if (!gst_video_info_set_format(&hub->d3d11_video_info, hub->appsrc_format, hub->width, hub->height))
	{
		destroy_d3d11_texture_slot(hub);
		return false;
	}
	hub->d3d11_info_valid = true;

	gst_d3d11_memory_init_once();
	hub->d3d11_allocator = gst_allocator_find(GST_D3D11_MEMORY_NAME);
	if (!hub->d3d11_allocator)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] GStreamer D3D11 allocator is unavailable");
		destroy_d3d11_texture_slot(hub);
		return false;
	}

	hub->d3d11_slot_count = created;
	hub->d3d11_slot_cursor = 0;
	hub->d3d11_texture_ready = true;
	blog(LOG_INFO, "[obs-gstreamer-master] Initialized %d D3D11 zero-copy direct texture slot(s) (requested=%d, appsrc_format=%s)",
		created, target_slots, gst_video_format_to_string(hub->appsrc_format));
	return true;
}

static bool push_d3d11_texture(gst_master_pipeline_t *hub, gs_texture_t *texture, uint64_t pts)
{
	if (g_atomic_int_get(&hub->pipeline_failed))
		return false;

	if (gs_get_device_type() != GS_DEVICE_DIRECT3D_11)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] GPU zero-copy requires the OBS Direct3D 11 graphics backend");
		return false;
	}

	uint32_t width = gs_texture_get_width(texture);
	uint32_t height = gs_texture_get_height(texture);
	if (width != hub->width || height != hub->height)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] D3D11 texture size %ux%u does not match pipeline size %ux%u",
			width, height, hub->width, hub->height);
		return false;
	}

	if (!hub->d3d11_texture_ready && !init_d3d11_texture_slot(hub))
		return false;

	gst_d3d11_texture_slot_t *slot = NULL;
	int count = hub->d3d11_slot_count;
	for (int attempt = 0; attempt < count; attempt++)
	{
		int idx = (int)((hub->d3d11_slot_cursor + (uint32_t)attempt) % (uint32_t)count);
		if (g_atomic_int_compare_and_exchange(&hub->d3d11_slots[idx].in_use, 0, 1))
		{
			slot = &hub->d3d11_slots[idx];
			hub->d3d11_slot_cursor = (uint32_t)((idx + 1) % count);
			break;
		}
	}

	/* If all texture slots are busy, drop frame immediately without stalling OBS render thread */
	if (!slot)
	{
		hub->texture_drop_count++;
		uint64_t drops = hub->texture_drop_count;
		if (drops == 1 || drops % 120 == 0)
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] Encoder busy: dropped D3D11 frame #%" PRIu64 " (all %d slot(s) in use, total drops: %" PRIu64 ")",
				hub->texture_push_count + 1, count, drops);
		}
		return true;
	}

	ID3D11Texture2D *d3d_texture = (ID3D11Texture2D *)gs_texture_get_obj(texture);
	if (!d3d_texture)
	{
		g_atomic_int_set(&slot->in_use, 0);
		blog(LOG_ERROR, "[obs-gstreamer-master] OBS texture has no native D3D11 resource");
		return false;
	}

	ID3D11Device *obs_dev = (ID3D11Device *)gs_get_device_obj();
	ID3D11DeviceContext *obs_ctx = NULL;
	if (obs_dev) ID3D11Device_GetImmediateContext(obs_dev, &obs_ctx);
	if (obs_ctx)
	{
		ID3D11DeviceContext_CopyResource(obs_ctx, (ID3D11Resource *)slot->texture, (ID3D11Resource *)d3d_texture);
		if (hub->d3d11_native_device)
		{
			ID3D11DeviceContext_Flush(obs_ctx);
		}
		ID3D11DeviceContext_Release(obs_ctx);
	}
	else
	{
		g_atomic_int_set(&slot->in_use, 0);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to get OBS immediate context for D3D11 CopyResource");
		return false;
	}

	if (!hub->d3d11_info_valid || !hub->d3d11_allocator)
	{
		g_atomic_int_set(&slot->in_use, 0);
		return false;
	}

	const GstVideoInfo *info = &hub->d3d11_video_info;
	ID3D11Texture2D *push_tex = (slot->gst_texture) ? slot->gst_texture : slot->texture;
	ID3D11Texture2D_AddRef(push_tex);
	GstMemory *memory = gst_d3d11_allocator_alloc_wrapped(
		GST_D3D11_ALLOCATOR(hub->d3d11_allocator), hub->d3d11_device, push_tex,
		GST_VIDEO_INFO_SIZE(info), slot, d3d11_texture_slot_release_notify);
	if (!memory)
	{
		ID3D11Texture2D_Release(push_tex);
		g_atomic_int_set(&slot->in_use, 0);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to wrap D3D11 texture slot as GstD3D11Memory");
		return false;
	}

	GstBuffer *buffer = gst_buffer_new();
	if (!buffer)
	{
		gst_memory_unref(memory);
		return false;
	}
	gst_buffer_append_memory(buffer, memory);

	gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
	gint strides[GST_VIDEO_MAX_PLANES] = {0};
	for (guint plane = 0; plane < GST_VIDEO_INFO_N_PLANES(info); plane++)
	{
		offsets[plane] = GST_VIDEO_INFO_PLANE_OFFSET(info, plane);
		strides[plane] = GST_VIDEO_INFO_PLANE_STRIDE(info, plane);
	}
	if (!gst_buffer_add_video_meta_full(buffer, GST_VIDEO_FRAME_FLAG_NONE, hub->appsrc_format, width, height,
		GST_VIDEO_INFO_N_PLANES(info), offsets, strides))
	{
		gst_buffer_unref(buffer);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to attach video metadata to D3D11 frame");
		return false;
	}

	uint64_t duration = hub->cached_frame_duration;
	GstClockTime buf_pts = compute_pipeline_pts(hub, pts, duration);
	GST_BUFFER_PTS(buffer) = buf_pts;
	GST_BUFFER_DTS(buffer) = buf_pts;
	GST_BUFFER_DURATION(buffer) = duration;
	hub->frame_index++;

	GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(hub->appsrc), buffer);
	if (flow != GST_FLOW_OK)
	{
		gint err_n = g_atomic_int_add(&hub->flow_error_log_count, 1) + 1;
		if (err_n == 1 || err_n % 100 == 0)
		{
			GstState pipe_cur = GST_STATE_VOID_PENDING, pipe_pend = GST_STATE_VOID_PENDING;
			GstStateChangeReturn pipe_ret = hub->pipe
				? gst_element_get_state(hub->pipe, &pipe_cur, &pipe_pend, 0)
				: GST_STATE_CHANGE_FAILURE;
			GstState src_cur = GST_STATE_VOID_PENDING, src_pend = GST_STATE_VOID_PENDING;
			GstStateChangeReturn src_ret = hub->appsrc
				? gst_element_get_state(hub->appsrc, &src_cur, &src_pend, 0)
				: GST_STATE_CHANGE_FAILURE;
			gboolean pad_flushing = FALSE;
			gboolean pad_eos = FALSE;
			if (hub->appsrc)
			{
				GstPad *src_pad = gst_element_get_static_pad(hub->appsrc, "src");
				if (src_pad)
				{
					pad_flushing = GST_PAD_IS_FLUSHING(src_pad);
					pad_eos = GST_PAD_IS_EOS(src_pad);
					gst_object_unref(src_pad);
				}
			}
			blog(LOG_ERROR, "[obs-gstreamer-master] D3D11 texture push failed (#%d): flow=%s hub=%p pipe=%p active_dest=%d pipe_state=%s/%s ret=%s appsrc_state=%s/%s ret=%s src_pad_flushing=%d src_pad_eos=%d encoder=%s",
				err_n,
				gst_flow_get_name(flow),
				(void *)hub,
				(void *)hub->pipe,
				g_atomic_int_get(&hub->active_destinations),
				gst_element_state_get_name(pipe_cur),
				gst_element_state_get_name(pipe_pend),
				gst_element_state_change_return_get_name(pipe_ret),
				gst_element_state_get_name(src_cur),
				gst_element_state_get_name(src_pend),
				gst_element_state_change_return_get_name(src_ret),
				pad_flushing ? 1 : 0,
				pad_eos ? 1 : 0,
				hub->selected_encoder ? hub->selected_encoder : "unknown");
		}
		return false;
	}

	uint64_t frame_number = ++hub->texture_push_count;
	if (frame_number == 1 || frame_number % 300 == 0)
	{
		blog(LOG_INFO, "[obs-gstreamer-master] D3D11 zero-copy frame #%" PRIu64
			" pushed (%ux%u, format=%s, slots=%d, drops=%" PRIu64 ")",
			frame_number, width, height,
			gst_video_format_to_string(hub->appsrc_format),
			count, hub->texture_drop_count);
	}
	return true;
}
#endif

#if HAVE_GST_GL
static void gl_texture_release_notify(gpointer user_data)
{
	gst_gl_texture_slot_t *slot = (gst_gl_texture_slot_t *)user_data;
	if (slot) g_atomic_int_set(&slot->in_use, 0);
}

static void destroy_gl_texture_slot(gst_master_pipeline_t *hub)
{
	if (!hub) return;
	bool need_gl_cleanup = false;
	for (int i = 0; i < GST_MASTER_MAX_GPU_SLOTS; i++)
	{
		gst_gl_texture_slot_t *slot = &hub->gl_slots[i];
		if (slot->read_fbo || slot->draw_fbo || slot->texture)
		{
			need_gl_cleanup = true;
			break;
		}
	}
	if (hub->gl_context && need_gl_cleanup)
	{
		obs_enter_graphics();
		GstGLFuncs *gl = (gs_get_device_type() == GS_DEVICE_OPENGL) ? hub->gl_context->gl_vtable : NULL;
		for (int i = 0; i < GST_MASTER_MAX_GPU_SLOTS; i++)
		{
			gst_gl_texture_slot_t *slot = &hub->gl_slots[i];
			if (gl)
			{
				if (slot->read_fbo) { gl->DeleteFramebuffers(1, &slot->read_fbo); slot->read_fbo = 0; }
				if (slot->draw_fbo) { gl->DeleteFramebuffers(1, &slot->draw_fbo); slot->draw_fbo = 0; }
				if (slot->texture) { gl->DeleteTextures(1, &slot->texture); slot->texture = 0; }
			}
			else
			{
				slot->read_fbo = 0;
				slot->draw_fbo = 0;
				slot->texture = 0;
			}
			slot->read_attachment_texture = 0;
			g_atomic_int_set(&slot->in_use, 0);
		}
		obs_leave_graphics();
	}
	else
	{
		for (int i = 0; i < GST_MASTER_MAX_GPU_SLOTS; i++)
		{
			gst_gl_texture_slot_t *slot = &hub->gl_slots[i];
			slot->read_fbo = 0;
			slot->draw_fbo = 0;
			slot->texture = 0;
			slot->read_attachment_texture = 0;
			g_atomic_int_set(&slot->in_use, 0);
		}
	}
	if (hub->gl_allocator)
	{
		gst_object_unref(hub->gl_allocator);
		hub->gl_allocator = NULL;
	}
	hub->gl_info_valid = false;
	hub->gl_slot_count = 0;
	hub->gl_slot_cursor = 0;
	hub->gl_texture_ready = false;
}

static bool init_gl_texture_slot(gst_master_pipeline_t *hub)
{
	if (hub->gl_texture_ready) return true;
	if ((!hub->gl_app_context || !hub->gl_context || !hub->gl_display) && !init_obs_gl_context(hub))
		return false;

	GstGLFuncs *gl = hub->gl_context->gl_vtable;
	if (!gl) return false;

	int target_slots = hub->gpu_buffer_slots;
	if (target_slots < 1) target_slots = GST_MASTER_DEFAULT_GPU_SLOTS;
	if (target_slots > GST_MASTER_MAX_GPU_SLOTS) target_slots = GST_MASTER_MAX_GPU_SLOTS;

	GLint previous_texture = 0;
	GLint previous_read_fbo = 0;
	GLint previous_draw_fbo = 0;
	gl->GetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
	gl->GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_fbo);
	gl->GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_fbo);

	int created = 0;
	for (int i = 0; i < target_slots; i++)
	{
		gst_gl_texture_slot_t *slot = &hub->gl_slots[i];
		gl->GenTextures(1, &slot->texture);
		gl->BindTexture(GL_TEXTURE_2D, slot->texture);
		gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		gl->TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, hub->width, hub->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		gl->GenFramebuffers(1, &slot->read_fbo);
		gl->GenFramebuffers(1, &slot->draw_fbo);
		if (slot->draw_fbo && slot->texture) {
			gl->BindFramebuffer(GL_DRAW_FRAMEBUFFER, slot->draw_fbo);
			gl->FramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
				GL_TEXTURE_2D, slot->texture, 0);
		}
		GLenum draw_status = slot->draw_fbo
			? gl->CheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)
			: 0;
		if (!slot->texture || !slot->read_fbo || !slot->draw_fbo ||
		    draw_status != GL_FRAMEBUFFER_COMPLETE || gl->GetError() != GL_NO_ERROR)
		{
			if (slot->read_fbo) { gl->DeleteFramebuffers(1, &slot->read_fbo); slot->read_fbo = 0; }
			if (slot->draw_fbo) { gl->DeleteFramebuffers(1, &slot->draw_fbo); slot->draw_fbo = 0; }
			if (slot->texture) { gl->DeleteTextures(1, &slot->texture); slot->texture = 0; }
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to allocate OpenGL RGB texture slot %d", i);
			break;
		}
		slot->read_attachment_texture = 0;
		g_atomic_int_set(&slot->in_use, 0);
		created++;
	}

	gl->BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)previous_read_fbo);
	gl->BindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)previous_draw_fbo);
	gl->BindTexture(GL_TEXTURE_2D, (GLuint)previous_texture);

	if (created == 0)
	{
		destroy_gl_texture_slot(hub);
		return false;
	}

	if (!gst_video_info_set_format(&hub->gl_video_info, GST_VIDEO_FORMAT_RGBA, hub->width, hub->height))
	{
		destroy_gl_texture_slot(hub);
		return false;
	}
	hub->gl_info_valid = true;

	gst_gl_memory_init_once();
	GstGLMemoryAllocator *allocator = gst_gl_memory_allocator_get_default(hub->gl_context);
	if (!allocator)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] GStreamer GLMemory allocator is unavailable");
		destroy_gl_texture_slot(hub);
		return false;
	}
	hub->gl_allocator = GST_ALLOCATOR(allocator);

	hub->gl_slot_count = created;
	hub->gl_slot_cursor = 0;
	hub->gl_texture_ready = true;
	blog(LOG_INFO, "[obs-gstreamer-master] Initialized %d OpenGL RGB texture slot(s) for GstGLMemory (requested=%d)",
		created, target_slots);
	return true;
}

static bool push_gl_texture(gst_master_pipeline_t *hub, gs_texture_t *texture, uint64_t pts)
{
	if (gs_get_device_type() != GS_DEVICE_OPENGL)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] OpenGL texture input requires the OBS OpenGL graphics backend");
		return false;
	}

	uint32_t width = gs_texture_get_width(texture);
	uint32_t height = gs_texture_get_height(texture);
	if (width != hub->width || height != hub->height)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] OpenGL texture size %ux%u does not match pipeline size %ux%u",
			width, height, hub->width, hub->height);
		return false;
	}

	if (!hub->gl_texture_ready && !init_gl_texture_slot(hub))
		return false;

	gst_gl_texture_slot_t *slot = NULL;
	int count = hub->gl_slot_count;
	for (int attempt = 0; attempt < count; attempt++)
	{
		int idx = (int)((hub->gl_slot_cursor + (uint32_t)attempt) % (uint32_t)count);
		if (g_atomic_int_compare_and_exchange(&hub->gl_slots[idx].in_use, 0, 1))
		{
			slot = &hub->gl_slots[idx];
			hub->gl_slot_cursor = (uint32_t)((idx + 1) % count);
			break;
		}
	}

	/* If all texture slots are busy, drop frame immediately without stalling OBS render thread */
	if (!slot)
	{
		hub->texture_drop_count++;
		uint64_t drops = hub->texture_drop_count;
		if (drops == 1 || drops % 120 == 0)
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] Encoder busy: dropped OpenGL frame #%" PRIu64 " (all %d slot(s) in use, total drops: %" PRIu64 ")",
				hub->texture_push_count + 1, count, drops);
		}
		return true;
	}

	const guint *tex_ptr = (const guint *)gs_texture_get_obj(texture);
	if (!tex_ptr || *tex_ptr == 0)
	{
		g_atomic_int_set(&slot->in_use, 0);
		blog(LOG_ERROR, "[obs-gstreamer-master] OBS texture has no valid OpenGL texture ID");
		return false;
	}
	guint tex_id = *tex_ptr;

	gs_flush();

	GstGLFuncs *gl = hub->gl_context->gl_vtable;
	GLint previous_read_fbo = 0;
	GLint previous_draw_fbo = 0;
	gl->GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_fbo);
	gl->GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_fbo);
	gl->BindFramebuffer(GL_READ_FRAMEBUFFER, slot->read_fbo);
	if (slot->read_attachment_texture != tex_id) {
		gl->FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			GL_TEXTURE_2D, tex_id, 0);
		if (gl->CheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
			gl->BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)previous_read_fbo);
			gl->BindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)previous_draw_fbo);
			g_atomic_int_set(&slot->in_use, 0);
			blog(LOG_ERROR, "[obs-gstreamer-master] OpenGL source texture framebuffer is incomplete");
			return false;
		}
		slot->read_attachment_texture = tex_id;
	}
	gl->BindFramebuffer(GL_DRAW_FRAMEBUFFER, slot->draw_fbo);
	gl->BlitFramebuffer(0, (GLint)height, (GLint)width, 0,
		0, 0, (GLint)width, (GLint)height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	gl->BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)previous_read_fbo);
	gl->BindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)previous_draw_fbo);
	gl->Flush();

	if (!hub->gl_info_valid || !hub->gl_allocator)
	{
		g_atomic_int_set(&slot->in_use, 0);
		return false;
	}

	GstVideoInfo *info = &hub->gl_video_info;
	GstGLVideoAllocationParams *params = gst_gl_video_allocation_params_new_wrapped_texture(
		hub->gl_context, NULL, info, 0, NULL,
		GST_GL_TEXTURE_TARGET_2D, GST_GL_RGBA8, slot->texture, slot, gl_texture_release_notify);
	GstGLBaseMemory *gl_mem = gst_gl_base_memory_alloc(
		GST_GL_BASE_MEMORY_ALLOCATOR(hub->gl_allocator), (GstGLAllocationParams *)params);
	gst_gl_allocation_params_free((GstGLAllocationParams *)params);

	if (!gl_mem)
	{
		g_atomic_int_set(&slot->in_use, 0);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to wrap copied OpenGL texture as GstGLMemory");
		return false;
	}

	GstBuffer *buffer = gst_buffer_new();
	if (!buffer)
	{
		gst_memory_unref(GST_MEMORY_CAST(gl_mem));
		return false;
	}
	gst_buffer_append_memory(buffer, GST_MEMORY_CAST(gl_mem));

	gsize offsets[GST_VIDEO_MAX_PLANES] = {0};
	gint strides[GST_VIDEO_MAX_PLANES] = {0};
	offsets[0] = GST_VIDEO_INFO_PLANE_OFFSET(info, 0);
	strides[0] = GST_VIDEO_INFO_PLANE_STRIDE(info, 0);
	if (!gst_buffer_add_video_meta_full(buffer, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_RGBA, width, height,
		1, offsets, strides))
	{
		gst_buffer_unref(buffer);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to attach RGBA video metadata to OpenGL frame");
		return false;
	}
	GstGLSyncMeta *sync_meta = gst_buffer_add_gl_sync_meta(hub->gl_context, buffer);
	if (!sync_meta)
	{
		gst_buffer_unref(buffer);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to add OpenGL synchronization metadata");
		return false;
	}
	gst_gl_sync_meta_set_sync_point(sync_meta, hub->gl_context);

	uint64_t duration = hub->cached_frame_duration;
	GstClockTime buf_pts = compute_pipeline_pts(hub, pts, duration);
	GST_BUFFER_PTS(buffer) = buf_pts;
	GST_BUFFER_DTS(buffer) = buf_pts;
	GST_BUFFER_DURATION(buffer) = duration;
	hub->frame_index++;

	GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(hub->appsrc), buffer);
	if (flow != GST_FLOW_OK)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] OpenGL RGB texture push failed: flow=%s",
			gst_flow_get_name(flow));
		return false;
	}

	uint64_t frame_number = ++hub->texture_push_count;
	if (frame_number == 1 || frame_number % 300 == 0)
	{
		blog(LOG_INFO, "[obs-gstreamer-master] OpenGL RGB texture frame #%" PRIu64
			" copied and pushed for GStreamer conversion (%ux%u, slots=%d, drops=%" PRIu64 ")",
			frame_number, width, height, count, hub->texture_drop_count);
	}
	return true;
}
#endif

void gst_master_pipeline_push_texture(gst_master_pipeline_t *hub, void *gpu_handle, uint64_t pts)
{
	if (!hub || !gpu_handle || g_atomic_int_get(&hub->active_destinations) <= 0 || !hub->appsrc) return;
	if (g_atomic_int_get(&hub->pipeline_failed)) return;

	gs_texture_t *tex = (gs_texture_t *)gpu_handle;
#if HAVE_GST_D3D11
	if (hub->gpu_input && hub->d3d11_device &&
	    (hub->is_d3d11_encoder || hub->custom_d3d11_memory))
	{
		push_d3d11_texture(hub, tex, pts);
		return;
	}
#endif
#if HAVE_GST_GL
	if (hub->gpu_input && hub->gl_app_context && hub->gl_rgb_pipeline)
	{
		push_gl_texture(hub, tex, pts);
		return;
	}
#endif
	uint64_t frame_number = ++hub->texture_push_count;
	uint32_t tex_w = gs_texture_get_width(tex);
	uint32_t tex_h = gs_texture_get_height(tex);
	enum gs_color_format fmt = gs_texture_get_color_format(tex);

	if (tex_w == 0 || tex_h == 0) return;

	if (!hub->stagesurf ||
	    gs_stagesurface_get_width(hub->stagesurf) != tex_w ||
	    gs_stagesurface_get_height(hub->stagesurf) != tex_h ||
	    gs_stagesurface_get_color_format(hub->stagesurf) != fmt)
	{
		if (hub->stagesurf)
		{
			gs_stagesurface_destroy(hub->stagesurf);
			hub->stagesurf = NULL;
		}
		hub->stagesurf = gs_stagesurface_create(tex_w, tex_h, fmt);
	}

	if (!hub->stagesurf)
	{
		if (frame_number == 1)
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to create %ux%u staging surface for format=%d",
				tex_w, tex_h, (int)fmt);
		return;
	}

	gs_stage_texture(hub->stagesurf, tex);

	uint8_t *src_data = NULL;
	uint32_t src_linesize = 0;
	if (!gs_stagesurface_map(hub->stagesurf, &src_data, &src_linesize))
	{
		static uint64_t last_map_fail_log = 0;
		uint64_t now_fail = os_gettime_ns();
		if (now_fail - last_map_fail_log > 5000000000ULL)
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to map %ux%u staging surface (device reset?); releasing surface",
				tex_w, tex_h);
			last_map_fail_log = now_fail;
		}
		gs_stagesurface_destroy(hub->stagesurf);
		hub->stagesurf = NULL;
		return;
	}

	if (fmt != GS_RGBA && fmt != GS_RGBA_UNORM && fmt != GS_BGRA &&
	    fmt != GS_BGRA_UNORM && fmt != GS_BGRX && fmt != GS_BGRX_UNORM)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Unsupported CPU staging texture format=%d for RGBA input",
			(int)fmt);
		gs_stagesurface_unmap(hub->stagesurf);
		return;
	}

	if ((size_t)tex_w > SIZE_MAX / 4 ||
	    (size_t)src_linesize < (size_t)tex_w * 4 ||
	    hub->height == 0 || hub->width > SIZE_MAX / 4 ||
	    (size_t)hub->width * 4 > SIZE_MAX / hub->height ||
	    (size_t)hub->width * 4 > G_MAXINT)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Invalid stride or RGBA frame size overflow in CPU staging path");
		gs_stagesurface_unmap(hub->stagesurf);
		return;
	}

	uint32_t copy_w = tex_w < hub->width ? tex_w : hub->width;
	uint32_t copy_h = tex_h < hub->height ? tex_h : hub->height;
	size_t row_bytes = (size_t)hub->width * 4;
	size_t total_size = row_bytes * hub->height;

	gstreamer_cpu_frame_slot_t *slot = (gstreamer_cpu_frame_slot_t *)hub->cpu_frame_slot;
	if (!slot || slot->size != total_size)
	{
		gstreamer_cpu_frame_slot_t *new_slot = gstreamer_cpu_frame_slot_create(total_size);
		if (!new_slot)
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to allocate reusable RGBA staging slot");
			gs_stagesurface_unmap(hub->stagesurf);
			return;
		}
		if (slot) gstreamer_cpu_frame_slot_unref(slot);
		hub->cpu_frame_slot = new_slot;
		slot = new_slot;
	}

	if (!g_atomic_int_compare_and_exchange(&slot->in_use, 0, 1))
	{
		uint64_t drops = ++hub->texture_drop_count;
		if (drops == 1 || drops % 120 == 0)
			blog(LOG_WARNING, "[obs-gstreamer-master] CPU encoder busy: dropped RGBA staging frame #%" PRIu64 " (total drops: %" PRIu64 ")",
				frame_number, drops);
		gs_stagesurface_unmap(hub->stagesurf);
		return;
	}

	bool swap_rb = fmt == GS_BGRA || fmt == GS_BGRA_UNORM || fmt == GS_BGRX || fmt == GS_BGRX_UNORM;
	bool force_opaque_alpha = fmt == GS_BGRX || fmt == GS_BGRX_UNORM;
	if (copy_w < hub->width || copy_h < hub->height)
		memset(slot->data, 0, total_size);

	if (!swap_rb && !force_opaque_alpha)
	{
		size_t copy_row_bytes = (size_t)copy_w * 4;
		if (copy_row_bytes == row_bytes && (size_t)src_linesize == row_bytes)
		{
			memcpy(slot->data, src_data, copy_row_bytes * copy_h);
		}
		else
		{
			for (uint32_t y = 0; y < copy_h; y++)
				memcpy(slot->data + (size_t)y * row_bytes, src_data + (size_t)y * src_linesize, copy_row_bytes);
		}
	}
	else
	{
		for (uint32_t y = 0; y < copy_h; y++)
		{
			const uint8_t *src_row = src_data + (size_t)y * src_linesize;
			uint8_t *dst_row = slot->data + (size_t)y * row_bytes;
			for (uint32_t x = 0; x < copy_w; x++)
			{
				size_t pixel_offset = (size_t)x * 4;
				dst_row[pixel_offset + 0] = src_row[pixel_offset + (swap_rb ? 2 : 0)];
				dst_row[pixel_offset + 1] = src_row[pixel_offset + 1];
				dst_row[pixel_offset + 2] = src_row[pixel_offset + (swap_rb ? 0 : 2)];
				dst_row[pixel_offset + 3] = force_opaque_alpha ? 255 : src_row[pixel_offset + 3];
			}
		}
	}

	GstBuffer *rgba_buf = gst_buffer_new_wrapped_full(
		GST_MEMORY_FLAG_READONLY, slot->data, total_size, 0, total_size,
		gstreamer_cpu_frame_slot_ref(slot), gstreamer_cpu_frame_slot_release_notify);
	if (!rgba_buf)
	{
		g_atomic_int_set(&slot->in_use, 0);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to wrap reusable RGBA staging buffer");
		gs_stagesurface_unmap(hub->stagesurf);
		return;
	}

	gsize rgba_offsets[GST_VIDEO_MAX_PLANES] = {0};
	gint rgba_strides[GST_VIDEO_MAX_PLANES] = {(gint)row_bytes};
	if (!gst_buffer_add_video_meta_full(rgba_buf, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_RGBA,
		hub->width, hub->height, 1, rgba_offsets, rgba_strides))
	{
		gst_buffer_unref(rgba_buf);
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to attach RGBA video metadata to staging frame");
		gs_stagesurface_unmap(hub->stagesurf);
		return;
	}

	uint64_t duration = hub->cached_frame_duration;
	GstClockTime buf_pts = compute_pipeline_pts(hub, pts, duration);
	GST_BUFFER_PTS(rgba_buf) = buf_pts;
	GST_BUFFER_DTS(rgba_buf) = buf_pts;
	GST_BUFFER_DURATION(rgba_buf) = duration;
	hub->frame_index++;

	GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(hub->appsrc), rgba_buf);
	if (flow != GST_FLOW_OK)
		blog(LOG_ERROR, "[obs-gstreamer-master] RGBA staging frame push failed: flow=%s",
			gst_flow_get_name(flow));
	else if (frame_number == 1 || frame_number % 300 == 0)
		blog(LOG_INFO, "[obs-gstreamer-master] Texture frame #%" PRIu64
			" pushed as RGBA (%ux%u texture, %ux%u submitted)",
			frame_number, tex_w, tex_h, copy_w, copy_h);

	gs_stagesurface_unmap(hub->stagesurf);
}

void gst_master_pipeline_push_raw_video(gst_master_pipeline_t *hub, struct video_data *frame)
{
	if (!hub || !frame || !frame->data[0] || g_atomic_int_get(&hub->active_destinations) <= 0 || !hub->appsrc) return;
	if (g_atomic_int_get(&hub->pipeline_failed)) return;

	if (hub->gpu_input)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Invalid CPU frame push on GPU pipeline");
		return;
	}

	gstreamer_video_frame_cache_t *cache = (gstreamer_video_frame_cache_t *)hub->cpu_frame_cache;
	if (!cache) return;

	const bool is_first_frame = (cache->mode == GSTREAMER_FRAME_MODE_UNSET);
	uint64_t t_start = is_first_frame ? os_gettime_ns() : 0;

	bool slot_busy = false;
	GstBuffer *buf = gstreamer_create_obs_video_buffer(
		&hub->raw_video_info,
		cache,
		(gstreamer_cpu_frame_slot_t *)hub->cpu_frame_slot,
		frame,
		&slot_busy);
	if (!buf)
	{
		if (slot_busy)
		{
			uint64_t dropped = ++hub->cpu_frame_drop_count;
			if (dropped == 1 || dropped % 300 == 0)
				blog(LOG_WARNING, "[obs-gstreamer-master] CPU encoder busy: dropped raw frame #%" PRIu64,
					dropped);
		}
		else
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to prepare CPU raw video buffer");
		}
		return;
	}

	uint64_t duration = hub->cached_frame_duration;
	GstClockTime buf_pts = compute_pipeline_pts(hub, frame->timestamp, duration);
	GST_BUFFER_PTS(buf) = buf_pts;
	GST_BUFFER_DTS(buf) = buf_pts;
	GST_BUFFER_DURATION(buf) = duration;
	hub->frame_index++;

	GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(hub->appsrc), buf);
	if (is_first_frame)
	{
		uint64_t t_elapsed_ns = os_gettime_ns() - t_start;
		blog(LOG_INFO, "[obs-gstreamer-master] Chosen video frame path: %s (%ux%u %s, linesize=[%u,%u], first_frame_push=%.3f ms, flow=%s)",
			gstreamer_frame_mode_name(cache->mode),
			hub->width, hub->height, gst_video_format_to_string(hub->appsrc_format),
			frame->linesize[0], frame->linesize[1],
			(double)t_elapsed_ns / 1000000.0, gst_flow_get_name(flow));
	}
	if (flow != GST_FLOW_OK)
		blog(LOG_ERROR, "[obs-gstreamer-master] Raw CPU frame push failed: flow=%s",
			gst_flow_get_name(flow));
}

static void master_wake_state_worker_locked(gst_master_pipeline_t *hub, hub_track_t track);

static void update_active_destinations(gst_master_pipeline_t *hub, int delta)
{
	if (!hub || delta == 0) return;

	g_mutex_lock(&hub->state_mutex);
	int prev = g_atomic_int_get(&hub->active_destinations);
	int updated = prev + delta;
	if (updated < 0)
		updated = 0;
	g_atomic_int_set(&hub->active_destinations, updated);
	hub_state_ctrl_on_active_changed(&hub->tracks[HUB_TRACK_VIDEO].ctrl, updated);
	hub->tracks[HUB_TRACK_VIDEO].active_subs = updated;

	if (prev == 0 && updated > 0 && !g_atomic_int_get(&hub->destroying))
	{
		g_atomic_int_set(&hub->pipeline_failed, 0);
		g_atomic_int_set(&hub->flow_error_log_count, 0);
		hub->texture_drop_count = 0;
		g_atomic_int_set(&hub->master_waiting_for_idr, 1);
		hub->idr_wait_start_ns = (uint64_t)g_get_monotonic_time() * 1000ULL;

		g_mutex_lock(&hub->pts_mutex);
		hub->has_first_pts = false;
		g_atomic_int_set(&hub->has_first_pts_atomic, 0);
		g_atomic_int_set(&hub->need_startup_keyframe, 1);
		hub->first_obs_pts = 0;
		hub->gst_base_running_time = 0;
		hub->last_pts = 0;
		hub->has_last_video_out_pts = false;
		hub->last_video_out_pts = 0;
		hub->stream_epoch++;
		hub->epoch_reset_gen++;
		g_mutex_unlock(&hub->pts_mutex);
	}
	else if (prev > 0 && updated == 0)
	{
		g_mutex_lock(&hub->pts_mutex);
		hub->has_first_pts = false;
		g_atomic_int_set(&hub->has_first_pts_atomic, 0);
		g_atomic_int_set(&hub->need_startup_keyframe, 0);
		g_mutex_unlock(&hub->pts_mutex);
	}

	master_wake_state_worker_locked(hub, HUB_TRACK_VIDEO);
	g_mutex_unlock(&hub->state_mutex);
}

struct branch_unlink_sync
{
	volatile gint refcount;
	GMutex lock;
	GCond cond;
	bool done;
	GstPad *tee_pad;
	GstPad *sink_pad;
};

static void branch_unlink_sync_unref(gpointer data)
{
	struct branch_unlink_sync *sync = (struct branch_unlink_sync *)data;
	if (!sync) return;
	if (g_atomic_int_dec_and_test(&sync->refcount))
	{
		if (sync->tee_pad) gst_object_unref(sync->tee_pad);
		if (sync->sink_pad) gst_object_unref(sync->sink_pad);
		g_cond_clear(&sync->cond);
		g_mutex_clear(&sync->lock);
		g_free(sync);
	}
}

static GstPadProbeReturn branch_unlink_idle_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	UNUSED_PARAMETER(pad);
	UNUSED_PARAMETER(info);
	struct branch_unlink_sync *sync = (struct branch_unlink_sync *)user_data;
	if (!sync) return GST_PAD_PROBE_REMOVE;

	if (sync->tee_pad && sync->sink_pad && gst_pad_is_linked(sync->tee_pad))
		gst_pad_unlink(sync->tee_pad, sync->sink_pad);

	g_mutex_lock(&sync->lock);
	sync->done = true;
	g_cond_signal(&sync->cond);
	g_mutex_unlock(&sync->lock);

	return GST_PAD_PROBE_REMOVE;
}

gst_master_branch_t *gst_master_branch_ref(gst_master_branch_t *branch)
{
	if (!branch) return NULL;
	g_atomic_int_inc(&branch->refcount);
	return branch;
}

void gst_master_branch_unref(gst_master_branch_t *branch)
{
	if (!branch) return;
	if (g_atomic_int_dec_and_test(&branch->refcount))
	{
		if (branch->error_user_data_destroy && branch->error_user_data)
			branch->error_user_data_destroy(branch->error_user_data);
		if (branch->extra_elements)
			g_ptr_array_unref(branch->extra_elements);
		bfree(branch->name);
		bfree(branch);
	}
}

void gst_master_pipeline_set_branch_error_cb(gst_master_pipeline_t *hub, gst_master_branch_t *branch, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify)
{
	if (!hub || !branch)
	{
		if (destroy_notify && user_data)
			destroy_notify(user_data);
		return;
	}
	g_mutex_lock(&hub->branch_mutex);
	GDestroyNotify old_destroy = branch->error_user_data_destroy;
	gpointer old_user_data = branch->error_user_data;
	branch->error_cb = cb;
	branch->error_user_data = user_data;
	branch->error_user_data_destroy = destroy_notify;
	g_mutex_unlock(&hub->branch_mutex);

	if (old_destroy && old_user_data)
		old_destroy(old_user_data);
}

bool gst_master_pipeline_has_errorignore(void)
{
	static gsize init = 0;
	static gboolean available = FALSE;
	if (g_once_init_enter(&init))
	{
		available = gst_master_pipeline_element_available("errorignore") ? TRUE : FALSE;
		if (!available)
			blog(LOG_WARNING, "[obs-gstreamer-master] GStreamer 'errorignore' element unavailable; branch flow-return isolation will rely on bus error handling only");
		g_once_init_leave(&init, 1);
	}
	return available != FALSE;
}

void gst_master_pipeline_set_branch_aux_element(gst_master_pipeline_t *hub, gst_master_branch_t *branch, GstElement *aux_element)
{
	if (!hub || !branch) return;
	g_mutex_lock(&hub->branch_mutex);
	GstElement *old_aux = branch->aux_element;
	branch->aux_element = aux_element ? gst_object_ref(aux_element) : NULL;
	g_mutex_unlock(&hub->branch_mutex);
	if (old_aux)
		gst_object_unref(old_aux);
}

void gst_master_pipeline_add_branch_extra_element(gst_master_pipeline_t *hub, gst_master_branch_t *branch, GstElement *elem)
{
	if (!hub || !branch || !elem) return;
	g_mutex_lock(&hub->branch_mutex);
	if (!branch->detaching)
	{
		if (!branch->extra_elements)
			branch->extra_elements = g_ptr_array_new_with_free_func(gst_object_unref);
		bool exists = false;
		for (guint i = 0; i < branch->extra_elements->len; i++)
		{
			if (g_ptr_array_index(branch->extra_elements, i) == elem)
			{
				exists = true;
				break;
			}
		}
		if (!exists)
			g_ptr_array_add(branch->extra_elements, gst_object_ref(elem));
	}
	g_mutex_unlock(&hub->branch_mutex);
}

void gst_master_pipeline_set_gpu_buffer_slots(gst_master_pipeline_t *hub, int slots)
{
	if (!hub) return;
	if (slots < 1) slots = 1;
	if (slots > GST_MASTER_MAX_GPU_SLOTS) slots = GST_MASTER_MAX_GPU_SLOTS;
	hub->gpu_buffer_slots = slots;
}

static void cleanup_failed_attach_branch(gst_master_pipeline_t *hub, gst_master_branch_t *branch, GstElement *branch_bin, bool already_in_pipe)
{
	g_mutex_lock(&hub->branch_mutex);
	bool removed = hub->branches ? g_ptr_array_remove_fast(hub->branches, branch) : false;
	bool was_detaching = branch->detaching;
	branch->detaching = true;

	GstPad *tee_pad = NULL;
	GstPad *sink_pad = NULL;
	GstElement *bin = NULL;
	GstElement *aux = NULL;
	GPtrArray *extra_elements = NULL;
	gulong keyframe_probe_id = 0;
	GstElement *pipe_ref = hub->pipe ? gst_object_ref(hub->pipe) : NULL;
	GstElement *tee_ref = hub->tee ? gst_object_ref(hub->tee) : NULL;
	if (!was_detaching)
	{
		tee_pad = branch->tee_pad;
		branch->tee_pad = NULL;
		sink_pad = branch->sink_pad;
		branch->sink_pad = NULL;
		bin = branch->bin;
		branch->bin = NULL;
		aux = branch->aux_element;
		branch->aux_element = NULL;
		extra_elements = branch->extra_elements;
		branch->extra_elements = NULL;
		keyframe_probe_id = branch->keyframe_probe_id;
		branch->keyframe_probe_id = 0;
	}
	g_mutex_unlock(&hub->branch_mutex);

	if (keyframe_probe_id && sink_pad)
		gst_pad_remove_probe(sink_pad, keyframe_probe_id);
	if (tee_pad)
	{
		if (sink_pad && gst_pad_is_linked(tee_pad))
			gst_pad_unlink(tee_pad, sink_pad);
		if (tee_ref)
			gst_element_release_request_pad(tee_ref, tee_pad);
		gst_object_unref(tee_pad);
	}
	if (!already_in_pipe && branch_bin && !was_detaching)
	{
		gst_element_set_state(branch_bin, GST_STATE_NULL);
		GstObject *parent = gst_object_get_parent(GST_OBJECT(branch_bin));
		if (pipe_ref && parent == GST_OBJECT(pipe_ref))
			gst_bin_remove(GST_BIN(pipe_ref), branch_bin);
		if (parent)
			gst_object_unref(parent);
	}
	if (sink_pad) gst_object_unref(sink_pad);
	if (bin) gst_object_unref(bin);
	if (aux) gst_object_unref(aux);
	if (extra_elements) g_ptr_array_unref(extra_elements);
	if (tee_ref) gst_object_unref(tee_ref);
	if (pipe_ref) gst_object_unref(pipe_ref);

	if (removed)
		gst_master_branch_unref(branch); /* drop hub ref only if we actually removed it */
	gst_master_branch_unref(branch); /* drop caller ref */
}

static gst_master_branch_t *attach_or_link_branch(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, bool already_in_pipe, bool activate_now, gst_master_branch_error_cb error_cb, gpointer error_user_data, GDestroyNotify error_user_data_destroy)
{
	if (!hub || !branch_bin || g_atomic_int_get(&hub->destroying))
	{
		if (error_user_data_destroy && error_user_data)
			error_user_data_destroy(error_user_data);
		return NULL;
	}

	g_mutex_lock(&hub->branch_mutex);
	GstElement *pipe_ref = (hub->pipe && !g_atomic_int_get(&hub->destroying)) ? gst_object_ref(hub->pipe) : NULL;
	GstElement *tee_ref = (hub->tee && !g_atomic_int_get(&hub->destroying)) ? gst_object_ref(hub->tee) : NULL;
	g_mutex_unlock(&hub->branch_mutex);
	if (!pipe_ref || !tee_ref)
	{
		if (pipe_ref) gst_object_unref(pipe_ref);
		if (tee_ref) gst_object_unref(tee_ref);
		if (error_user_data_destroy && error_user_data)
			error_user_data_destroy(error_user_data);
		return NULL;
	}

	GstPad *sink_pad = gst_element_get_static_pad(branch_bin, "sink");
	if (!sink_pad)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Branch '%s' has no static/ghost 'sink' pad for hub_tee",
			name ? name : "branch");
		gst_object_unref(tee_ref);
		gst_object_unref(pipe_ref);
		if (error_user_data_destroy && error_user_data)
			error_user_data_destroy(error_user_data);
		return NULL;
	}

	gst_master_branch_t *branch = bzalloc(sizeof(gst_master_branch_t));
	/* Two refs initially: one owned by hub->branches, one returned to caller */
	g_atomic_int_set(&branch->refcount, 2);
	branch->hub = hub;
	branch->bin = gst_object_ref(branch_bin);
	branch->sink_pad = gst_object_ref(sink_pad);
	branch->name = bstrdup(name ? name : "Branch");
	branch->error_cb = error_cb;
	branch->error_user_data = error_user_data;
	branch->error_user_data_destroy = error_user_data_destroy;
	g_atomic_int_set(&branch->waiting_for_keyframe, wait_for_keyframe ? 1 : 0);
	/* Keep active=0 until sync+link succeed and update_active_destinations(hub, 1) runs */
	g_atomic_int_set(&branch->active, 0);

	/* Add bin to hub->pipe WITHOUT holding branch_mutex so sync bus errors never deadlock */
	if (!already_in_pipe && !gst_bin_add(GST_BIN(pipe_ref), branch_bin))
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to add branch '%s' into master pipeline", branch->name);
		gst_object_unref(branch->sink_pad);
		gst_object_unref(branch->bin);
		branch->sink_pad = NULL;
		branch->bin = NULL;
		gst_object_unref(sink_pad);
		gst_object_unref(tee_ref);
		gst_object_unref(pipe_ref);
		gst_master_branch_unref(branch); /* drop hub ref */
		gst_master_branch_unref(branch); /* drop caller ref */
		return NULL;
	}

	/* Register branch BEFORE syncing state so any synchronous GST_MESSAGE_ERROR is isolated to this branch */
	g_mutex_lock(&hub->branch_mutex);
	if (!hub->branches)
		hub->branches = g_ptr_array_new();
	g_ptr_array_add(hub->branches, branch);
	g_mutex_unlock(&hub->branch_mutex);

	GstObject *bin_parent_before = gst_object_get_parent(GST_OBJECT(branch_bin));
	gboolean parent_matches = (bin_parent_before == GST_OBJECT(pipe_ref));
	gboolean bin_locked = gst_element_is_locked_state(branch_bin);
	GstState pipe_cur = GST_STATE_VOID_PENDING, pipe_pend = GST_STATE_VOID_PENDING;
	GstState bin_cur = GST_STATE_VOID_PENDING, bin_pend = GST_STATE_VOID_PENDING;
	GstStateChangeReturn pipe_state_ret = gst_element_get_state(pipe_ref, &pipe_cur, &pipe_pend, 0);
	GstStateChangeReturn bin_state_ret = gst_element_get_state(branch_bin, &bin_cur, &bin_pend, 0);

	blog(LOG_INFO, "[obs-gstreamer-master] attach_or_link_branch: syncing state for branch '%s' (already_in_pipe=%d, parent=%p, pipe=%p, parent_matches=%d, locked=%d, pipe_state=%s/%s ret=%d, bin_state=%s/%s ret=%d)",
		branch->name,
		already_in_pipe ? 1 : 0,
		(void *)bin_parent_before,
		(void *)pipe_ref,
		parent_matches ? 1 : 0,
		bin_locked ? 1 : 0,
		gst_element_state_get_name(pipe_cur),
		gst_element_state_get_name(pipe_pend),
		(int)pipe_state_ret,
		gst_element_state_get_name(bin_cur),
		gst_element_state_get_name(bin_pend),
		(int)bin_state_ret);
	if (bin_parent_before)
		gst_object_unref(bin_parent_before);

	/* Never sync/link a new branch into a pipeline that has dropped to NULL/READY */
	if (pipe_cur < GST_STATE_PAUSED &&
	    (pipe_pend == GST_STATE_VOID_PENDING || pipe_pend < GST_STATE_PAUSED))
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Refusing to %s branch '%s' while master pipeline %p is in %s/%s (ret=%s)",
			already_in_pipe ? "link" : "attach",
			branch->name,
			(void *)pipe_ref,
			gst_element_state_get_name(pipe_cur),
			gst_element_state_get_name(pipe_pend),
			gst_element_state_change_return_get_name(pipe_state_ret));
		gst_object_unref(sink_pad);
		gst_object_unref(tee_ref);
		gst_object_unref(pipe_ref);
		cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
		return NULL;
	}

	bool link_before_sync = (already_in_pipe && bin_cur < GST_STATE_PAUSED);
	if (link_before_sync)
	{
		/* Pre-parented RTSP branch kept in READY (FLUSHING sink pad): link tee -> sink
		 * FIRST so sticky CAPS on hub_tee do NOT flush synchronously on this thread during
		 * gst_pad_link(), then unlock and sync branch_bin with hub->pipe. */
		blog(LOG_INFO, "[obs-gstreamer-master] attach_or_link_branch: linking READY branch '%s' before state sync",
			branch->name);

		GstPad *tee_pad = gst_element_request_pad_simple(tee_ref, "src_%u");
		if (!tee_pad)
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to request src pad from hub_tee for branch '%s'", branch->name);
			gst_element_set_locked_state(branch_bin, FALSE);
			gst_object_unref(sink_pad);
			gst_object_unref(tee_ref);
			gst_object_unref(pipe_ref);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}

		gulong keyframe_probe_id = 0;
		if (wait_for_keyframe)
		{
			keyframe_probe_id = gst_pad_add_probe(
				sink_pad,
				GST_PAD_PROBE_TYPE_BUFFER,
				branch_keyframe_gate_probe,
				gst_master_branch_ref(branch),
				(GDestroyNotify)gst_master_branch_unref);
		}

		GstPad *tee_pad_ref = gst_object_ref(tee_pad);
		g_mutex_lock(&hub->branch_mutex);
		if (branch->detaching || g_atomic_int_get(&branch->failed))
		{
			g_mutex_unlock(&hub->branch_mutex);
			if (keyframe_probe_id)
				gst_pad_remove_probe(sink_pad, keyframe_probe_id);
			gst_element_release_request_pad(tee_ref, tee_pad_ref);
			gst_object_unref(tee_pad_ref);
			gst_object_unref(tee_pad);
			gst_element_set_locked_state(branch_bin, FALSE);
			gst_object_unref(sink_pad);
			gst_object_unref(tee_ref);
			gst_object_unref(pipe_ref);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}
		branch->tee_pad = tee_pad;
		branch->keyframe_probe_id = keyframe_probe_id;
		g_mutex_unlock(&hub->branch_mutex);

		GstPadLinkReturn link_ret = gst_pad_link(tee_pad_ref, sink_pad);
		gst_object_unref(tee_pad_ref);
		gst_object_unref(sink_pad);
		gst_object_unref(tee_ref);
		if (link_ret != GST_PAD_LINK_OK || g_atomic_int_get(&branch->failed))
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to link hub_tee -> branch '%s': %s",
				branch->name, gst_pad_link_get_name(link_ret));
			gst_element_set_locked_state(branch_bin, FALSE);
			gst_object_unref(pipe_ref);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}

		gst_element_set_locked_state(branch_bin, FALSE);
		gboolean sync_ok = gst_element_sync_state_with_parent(branch_bin);
		gst_object_unref(pipe_ref);
		gboolean branch_failed = (g_atomic_int_get(&branch->failed) != 0);
		if (!sync_ok || branch_failed)
		{
			GstState bin_cur_after = GST_STATE_VOID_PENDING, bin_pend_after = GST_STATE_VOID_PENDING;
			GstStateChangeReturn bin_ret_after = gst_element_get_state(branch_bin, &bin_cur_after, &bin_pend_after, 0);
			blog(LOG_ERROR, "[obs-gstreamer-master] Branch '%s' failed post-link state sync (sync_ok=%d, branch_failed=%d, bin_state_after=%s/%s ret=%d); isolating without affecting master",
				branch->name,
				sync_ok ? 1 : 0,
				branch_failed ? 1 : 0,
				gst_element_state_get_name(bin_cur_after),
				gst_element_state_get_name(bin_pend_after),
				(int)bin_ret_after);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}
		blog(LOG_INFO, "[obs-gstreamer-master] attach_or_link_branch: linked and synced READY branch '%s'", branch->name);
	}
	else
	{
		gst_element_set_locked_state(branch_bin, FALSE);
		gboolean sync_ok = gst_element_sync_state_with_parent(branch_bin);
		gboolean branch_failed = (g_atomic_int_get(&branch->failed) != 0);
		if (!sync_ok || branch_failed)
		{
			GstState bin_cur_after = GST_STATE_VOID_PENDING, bin_pend_after = GST_STATE_VOID_PENDING;
			GstStateChangeReturn bin_ret_after = gst_element_get_state(branch_bin, &bin_cur_after, &bin_pend_after, 0);
			blog(LOG_ERROR, "[obs-gstreamer-master] Branch '%s' failed to sync state with master pipeline (sync_ok=%d, branch_failed=%d, bin_state_after=%s/%s ret=%d); isolating without affecting master",
				branch->name,
				sync_ok ? 1 : 0,
				branch_failed ? 1 : 0,
				gst_element_state_get_name(bin_cur_after),
				gst_element_state_get_name(bin_pend_after),
				(int)bin_ret_after);

			if (GST_IS_BIN(branch_bin))
			{
				GstIterator *it = gst_bin_iterate_elements(GST_BIN(branch_bin));
				if (it)
				{
					GValue item = G_VALUE_INIT;
					while (gst_iterator_next(it, &item) == GST_ITERATOR_OK)
					{
						GstElement *child = GST_ELEMENT(g_value_get_object(&item));
						if (child)
						{
							GstState c_cur = GST_STATE_VOID_PENDING, c_pend = GST_STATE_VOID_PENDING;
							GstStateChangeReturn c_ret = gst_element_get_state(child, &c_cur, &c_pend, 0);
							blog(LOG_ERROR, "[obs-gstreamer-master]   child '%s': locked=%d state=%s/%s ret=%d",
								GST_ELEMENT_NAME(child),
								gst_element_is_locked_state(child) ? 1 : 0,
								gst_element_state_get_name(c_cur),
								gst_element_state_get_name(c_pend),
								(int)c_ret);
						}
						g_value_reset(&item);
					}
					g_value_unset(&item);
					gst_iterator_free(it);
				}
			}

			gst_object_unref(sink_pad);
			gst_object_unref(tee_ref);
			gst_object_unref(pipe_ref);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}
		blog(LOG_INFO, "[obs-gstreamer-master] attach_or_link_branch: synced state for branch '%s'; requesting tee pad",
			branch->name);

		GstPad *tee_pad = gst_element_request_pad_simple(tee_ref, "src_%u");
		if (!tee_pad)
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to request src pad from hub_tee for branch '%s'", branch->name);
			gst_object_unref(sink_pad);
			gst_object_unref(tee_ref);
			gst_object_unref(pipe_ref);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}

		gulong keyframe_probe_id = 0;
		if (wait_for_keyframe)
		{
			keyframe_probe_id = gst_pad_add_probe(
				sink_pad,
				GST_PAD_PROBE_TYPE_BUFFER,
				branch_keyframe_gate_probe,
				gst_master_branch_ref(branch),
				(GDestroyNotify)gst_master_branch_unref);
		}

		GstPad *tee_pad_ref = gst_object_ref(tee_pad);
		g_mutex_lock(&hub->branch_mutex);
		if (branch->detaching || g_atomic_int_get(&branch->failed))
		{
			g_mutex_unlock(&hub->branch_mutex);
			if (keyframe_probe_id)
				gst_pad_remove_probe(sink_pad, keyframe_probe_id);
			gst_element_release_request_pad(tee_ref, tee_pad_ref);
			gst_object_unref(tee_pad_ref);
			gst_object_unref(tee_pad);
			gst_object_unref(sink_pad);
			gst_object_unref(tee_ref);
			gst_object_unref(pipe_ref);
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}
		branch->tee_pad = tee_pad;
		branch->keyframe_probe_id = keyframe_probe_id;
		g_mutex_unlock(&hub->branch_mutex);

		blog(LOG_INFO, "[obs-gstreamer-master] attach_or_link_branch: linking hub_tee -> branch '%s'", branch->name);
		GstPadLinkReturn link_ret = gst_pad_link(tee_pad_ref, sink_pad);
		gst_object_unref(tee_pad_ref);
		gst_object_unref(sink_pad);
		gst_object_unref(tee_ref);
		gst_object_unref(pipe_ref);
		if (link_ret != GST_PAD_LINK_OK || g_atomic_int_get(&branch->failed))
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to link hub_tee -> branch '%s': %s",
				branch->name, gst_pad_link_get_name(link_ret));
			cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
			return NULL;
		}
	}

	g_mutex_lock(&hub->branch_mutex);
	bool aborted = branch->detaching || g_atomic_int_get(&branch->failed);
	g_mutex_unlock(&hub->branch_mutex);
	if (aborted)
	{
		cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
		return NULL;
	}

	if (!activate_now)
	{
		blog(LOG_INFO, "[obs-gstreamer-master] Branch '%s' %s to hub_tee (deferred activation)",
			branch->name, already_in_pipe ? "linked" : "attached");
		return branch;
	}

	/* Increment active_destinations before flipping branch->active=1 so a racing detach never undercounts */
	blog(LOG_INFO, "[obs-gstreamer-master] attach_or_link_branch: activating destination for branch '%s'", branch->name);
	update_active_destinations(hub, 1);

	g_mutex_lock(&hub->branch_mutex);
	if (branch->detaching || g_atomic_int_get(&branch->failed))
	{
		g_mutex_unlock(&hub->branch_mutex);
		update_active_destinations(hub, -1);
		cleanup_failed_attach_branch(hub, branch, branch_bin, already_in_pipe);
		return NULL;
	}
	g_atomic_int_set(&branch->active, 1);
	g_mutex_unlock(&hub->branch_mutex);

	blog(LOG_INFO, "[obs-gstreamer-master] Branch '%s' attached directly to hub_tee (single pipeline, shared clock)",
		branch->name);
	if (g_atomic_int_get(&hub->has_first_pts_atomic) != 0)
		gst_master_pipeline_request_keyframe(hub);
	return branch;
}

gst_master_branch_t *gst_master_pipeline_attach_branch(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe)
{
	return attach_or_link_branch(hub, branch_bin, name, wait_for_keyframe, false, true, NULL, NULL, NULL);
}

gst_master_branch_t *gst_master_pipeline_attach_branch_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify)
{
	return attach_or_link_branch(hub, branch_bin, name, wait_for_keyframe, false, true, cb, user_data, destroy_notify);
}

gst_master_branch_t *gst_master_pipeline_attach_branch_deferred_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify)
{
	return attach_or_link_branch(hub, branch_bin, name, wait_for_keyframe, false, false, cb, user_data, destroy_notify);
}

gst_master_branch_t *gst_master_pipeline_link_branch(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe)
{
	return attach_or_link_branch(hub, branch_bin, name, wait_for_keyframe, true, true, NULL, NULL, NULL);
}

gst_master_branch_t *gst_master_pipeline_link_branch_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify)
{
	return attach_or_link_branch(hub, branch_bin, name, wait_for_keyframe, true, true, cb, user_data, destroy_notify);
}

gst_master_branch_t *gst_master_pipeline_link_branch_deferred_with_error_cb(gst_master_pipeline_t *hub, GstElement *branch_bin, const char *name, bool wait_for_keyframe, gst_master_branch_error_cb cb, gpointer user_data, GDestroyNotify destroy_notify)
{
	return attach_or_link_branch(hub, branch_bin, name, wait_for_keyframe, true, false, cb, user_data, destroy_notify);
}

static void detach_branch_internal(gst_master_pipeline_t *hub, gst_master_branch_t *branch, bool decrement_active)
{
	if (!hub || !branch) return;

	g_mutex_lock(&hub->branch_mutex);
	if (branch->detaching)
	{
		g_mutex_unlock(&hub->branch_mutex);
		return;
	}
	branch->detaching = true;

	bool removed = false;
	if (hub->branches)
	{
		for (guint i = 0; i < hub->branches->len; i++)
		{
			if (g_ptr_array_index(hub->branches, i) == branch)
			{
				g_ptr_array_remove_index(hub->branches, i);
				removed = true;
				break;
			}
		}
	}

	GstPad *tee_pad = branch->tee_pad;
	branch->tee_pad = NULL;
	GstPad *sink_pad = branch->sink_pad;
	branch->sink_pad = NULL;
	gulong probe_id = branch->keyframe_probe_id;
	branch->keyframe_probe_id = 0;
	GstElement *bin = branch->bin;
	branch->bin = NULL;
	GstElement *aux = branch->aux_element;
	branch->aux_element = NULL;
	GPtrArray *extra_elements = branch->extra_elements;
	branch->extra_elements = NULL;
	GstElement *pipe_ref = hub->pipe ? gst_object_ref(hub->pipe) : NULL;
	GstElement *tee_ref = hub->tee ? gst_object_ref(hub->tee) : NULL;
	g_mutex_unlock(&hub->branch_mutex);

	if (probe_id && sink_pad)
	{
		gst_pad_remove_probe(sink_pad, probe_id);
	}

	if (tee_pad && sink_pad)
	{
		GstState cur_state = GST_STATE_NULL;
		if (pipe_ref)
			gst_element_get_state(pipe_ref, &cur_state, NULL, 0);

		if (cur_state >= GST_STATE_PAUSED)
		{
			struct branch_unlink_sync *sync = g_new0(struct branch_unlink_sync, 1);
			g_atomic_int_set(&sync->refcount, 2);
			g_mutex_init(&sync->lock);
			g_cond_init(&sync->cond);
			sync->tee_pad = gst_object_ref(tee_pad);
			sync->sink_pad = gst_object_ref(sink_pad);

			gulong unlink_probe_id = gst_pad_add_probe(
				tee_pad,
				GST_PAD_PROBE_TYPE_IDLE,
				branch_unlink_idle_probe,
				sync,
				branch_unlink_sync_unref);

			g_mutex_lock(&sync->lock);
			gint64 deadline = g_get_monotonic_time() + 250 * G_TIME_SPAN_MILLISECOND;
			while (!sync->done)
			{
				if (!g_cond_wait_until(&sync->cond, &sync->lock, deadline))
					break;
			}
			bool was_done = sync->done;
			g_mutex_unlock(&sync->lock);

			if (!was_done)
			{
				if (unlink_probe_id)
					gst_pad_remove_probe(tee_pad, unlink_probe_id);
				if (gst_pad_is_linked(tee_pad))
					gst_pad_unlink(tee_pad, sink_pad);
			}

			branch_unlink_sync_unref(sync);
		}
		else if (gst_pad_is_linked(tee_pad))
		{
			gst_pad_unlink(tee_pad, sink_pad);
		}
	}

	if (tee_pad)
	{
		if (tee_ref)
			gst_element_release_request_pad(tee_ref, tee_pad);
		gst_object_unref(tee_pad);
	}

	if (bin)
	{
		gst_element_set_state(bin, GST_STATE_NULL);
		GstObject *parent = gst_object_get_parent(GST_OBJECT(bin));
		if (pipe_ref && parent == GST_OBJECT(pipe_ref))
			gst_bin_remove(GST_BIN(pipe_ref), bin);
		if (parent)
			gst_object_unref(parent);
		gst_object_unref(bin);
	}

	if (aux)
		gst_object_unref(aux);
	if (extra_elements)
		g_ptr_array_unref(extra_elements);
	if (sink_pad)
		gst_object_unref(sink_pad);
	if (tee_ref)
		gst_object_unref(tee_ref);
	if (pipe_ref)
		gst_object_unref(pipe_ref);

	blog(LOG_INFO, "[obs-gstreamer-master] Branch '%s' detached from hub_tee",
		branch->name ? branch->name : "branch");
	bool was_active = g_atomic_int_compare_and_exchange(&branch->active, 1, 0);

	if (removed && decrement_active && was_active)
		update_active_destinations(hub, -1);

	if (removed)
		gst_master_branch_unref(branch); /* drop hub->branches ref */
}

void gst_master_pipeline_detach_branch(gst_master_pipeline_t *hub, gst_master_branch_t *branch)
{
	if (!branch) return;
	if (hub)
		detach_branch_internal(hub, branch, true);
	gst_master_branch_unref(branch); /* drop caller ref */
}

void gst_master_pipeline_set_branch_active(gst_master_pipeline_t *hub, gst_master_branch_t *branch, bool active)
{
	if (!hub || !branch) return;
	if (g_atomic_int_get(&branch->failed)) return;

	bool do_update = false;
	g_mutex_lock(&hub->branch_mutex);
	if (active)
	{
		if (!branch->detaching && g_atomic_int_compare_and_exchange(&branch->active, 0, 1))
		{
			g_atomic_int_set(&branch->waiting_for_keyframe, 1);
			do_update = true;
		}
	}
	else
	{
		if (g_atomic_int_compare_and_exchange(&branch->active, 1, 0))
			do_update = true;
	}
	g_mutex_unlock(&hub->branch_mutex);

	if (do_update)
		update_active_destinations(hub, active ? 1 : -1);
}

void gst_master_pipeline_ensure_paused(gst_master_pipeline_t *hub)
{
	if (!hub || g_atomic_int_get(&hub->destroying)) return;
	master_wake_state_worker(hub, HUB_TRACK_VIDEO);
}

void gst_master_pipeline_restore_bus_handler(gst_master_pipeline_t *hub)
{
	if (!hub || g_atomic_int_get(&hub->destroying)) return;

	g_mutex_lock(&hub->branch_mutex);
	GstElement *pipe_ref = (hub->pipe && !g_atomic_int_get(&hub->destroying)) ? gst_object_ref(hub->pipe) : NULL;
	g_mutex_unlock(&hub->branch_mutex);

	if (!pipe_ref) return;
	GstBus *bus = gst_element_get_bus(pipe_ref);
	if (bus)
	{
		gst_bus_set_sync_handler(bus, master_bus_sync_handler, hub, NULL);
		gst_object_unref(bus);
	}
	gst_object_unref(pipe_ref);
}

/* =========================================================================
 * v4.4 Pub-Sub Hub Runtime Implementation
 * ========================================================================= */

static inline uint64_t hub_now_ns(void)
{
	return (uint64_t)g_get_monotonic_time() * 1000ULL;
}

static const char *hub_track_name(hub_track_t t)
{
	switch (t) {
	case HUB_TRACK_VIDEO: return "video";
	case HUB_TRACK_OPUS:  return "opus";
	case HUB_TRACK_AAC:   return "aac";
	default:              return "unknown";
	}
}

/* --- Custom branch-local GstHubRecoveryMeta (transform_func returns FALSE) --- */

static gboolean hub_recovery_meta_init(GstMeta *meta, gpointer params, GstBuffer *buffer)
{
	UNUSED_PARAMETER(params);
	UNUSED_PARAMETER(buffer);
	GstHubRecoveryMeta *rm = (GstHubRecoveryMeta *)meta;
	rm->branch_gen = 0;
	rm->recovery_token = 0;
	return TRUE;
}

static gboolean hub_recovery_meta_transform(GstBuffer *transbuf, GstMeta *meta,
                                            GstBuffer *buffer, GQuark type, gpointer data)
{
	UNUSED_PARAMETER(transbuf);
	UNUSED_PARAMETER(meta);
	UNUSED_PARAMETER(buffer);
	UNUSED_PARAMETER(type);
	UNUSED_PARAMETER(data);
	/* MUST return FALSE so branch-local recovery meta never leaks past appsrc */
	return FALSE;
}

GType gst_hub_recovery_meta_api_get_type(void)
{
	static GType type = 0;
	static const gchar *tags[] = { NULL };
	if (g_once_init_enter(&type)) {
		GType t = gst_meta_api_type_register("GstHubRecoveryMetaAPI", tags);
		g_once_init_leave(&type, t);
	}
	return type;
}

const GstMetaInfo *gst_hub_recovery_meta_get_info(void)
{
	static const GstMetaInfo *meta_info = NULL;
	if (g_once_init_enter(&meta_info)) {
		const GstMetaInfo *mi = gst_meta_register(
			GST_HUB_RECOVERY_META_API_TYPE,
			"GstHubRecoveryMeta",
			sizeof(GstHubRecoveryMeta),
			hub_recovery_meta_init,
			NULL,
			hub_recovery_meta_transform);
		g_once_init_leave(&meta_info, mi);
	}
	return meta_info;
}

GstHubRecoveryMeta *gst_buffer_add_hub_recovery_meta(GstBuffer *buffer, uint64_t branch_gen, uint64_t recovery_token)
{
	if (!buffer) return NULL;
	GstHubRecoveryMeta *rm = (GstHubRecoveryMeta *)gst_buffer_add_meta(buffer, gst_hub_recovery_meta_get_info(), NULL);
	if (rm) {
		rm->branch_gen = branch_gen;
		rm->recovery_token = recovery_token;
	}
	return rm;
}

GstHubRecoveryMeta *gst_buffer_get_hub_recovery_meta(GstBuffer *buffer)
{
	if (!buffer) return NULL;
	return (GstHubRecoveryMeta *)gst_buffer_get_meta(buffer, GST_HUB_RECOVERY_META_API_TYPE);
}

/* --- Two explicit wake helpers (zero self-deadlock) --- */

/* PRECONDITION: caller ALREADY holds hub->state_mutex */
static void master_wake_state_worker_locked(gst_master_pipeline_t *hub, hub_track_t track)
{
	if (!hub || track >= HUB_TRACK_COUNT) return;
	hub->tracks[track].state_wake_pending = true;
	g_cond_signal(&hub->state_cond);
}

/* PRECONDITION: caller MUST NOT hold hub->state_mutex */
void master_wake_state_worker(gst_master_pipeline_t *hub, hub_track_t track)
{
	if (!hub || track >= HUB_TRACK_COUNT) return;
	g_mutex_lock(&hub->state_mutex);
	master_wake_state_worker_locked(hub, track);
	g_mutex_unlock(&hub->state_mutex);
}

/* Coalesced IDR request (min 250 ms interval) */
void gst_master_pipeline_request_keyframe(gst_master_pipeline_t *hub)
{
	if (!hub || g_atomic_int_get(&hub->destroying)) return;

	uint64_t now = hub_now_ns();
	g_mutex_lock(&hub->state_mutex);
	hub_track_state_t *vt = &hub->tracks[HUB_TRACK_VIDEO];
	if (vt->last_idr_req_ns > 0 && now > vt->last_idr_req_ns &&
	    (now - vt->last_idr_req_ns) < HUB_IDR_COALESCE_NS) {
		g_mutex_unlock(&hub->state_mutex);
		return;
	}
	vt->last_idr_req_ns = now;
	GstElement *sink_ref = (vt->appsink && !g_atomic_int_get(&hub->destroying))
		? gst_object_ref(vt->appsink) : NULL;
	g_mutex_unlock(&hub->state_mutex);

	if (!sink_ref) {
		/* Fallback to legacy tee if present (custom tee pipeline) */
		g_mutex_lock(&hub->branch_mutex);
		GstElement *tee_ref = (hub->tee && !g_atomic_int_get(&hub->destroying))
			? gst_object_ref(hub->tee) : NULL;
		g_mutex_unlock(&hub->branch_mutex);
		if (tee_ref) {
			GstEvent *ev = gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0);
			gst_element_send_event(tee_ref, ev);
			gst_object_unref(tee_ref);
		}
		return;
	}

	GstEvent *event = gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0);
	gst_element_send_event(sink_ref, event);
	gst_object_unref(sink_ref);
}

/* --- AAC Encoder Probing (fallback order: fdkaacenc -> avenc_aac -> voaacenc) --- */

const char *gst_master_pipeline_select_aac_encoder(void)
{
	if (gst_master_pipeline_element_available("fdkaacenc"))
		return "fdkaacenc";
	if (gst_master_pipeline_element_available("avenc_aac"))
		return "avenc_aac";
	if (gst_master_pipeline_element_available("voaacenc"))
		return "voaacenc";
	return NULL;
}

bool gst_master_pipeline_is_h265(gst_master_pipeline_t *hub)
{
	return hub && hub->is_h265;
}

GMainContext *gst_master_pipeline_get_main_context(gst_master_pipeline_t *hub)
{
	return hub ? hub->hub_main_ctx : NULL;
}

/* --- SPSC Queue Helpers --- */

static void hub_spsc_queue_init(hub_spsc_queue_t *q, size_t cap)
{
	g_mutex_init(&q->lock);
	hub_ring_ctrl_init(&q->ctrl, cap);
	q->slots = g_new0(hub_spsc_slot_t, cap);
	hub_latency_stats_init(&q->residence_stats);
}

static void hub_spsc_queue_clear_and_free(hub_spsc_queue_t *q)
{
	if (!q->slots) return;
	g_mutex_lock(&q->lock);
	for (size_t i = 0; i < q->ctrl.cap; i++) {
		if (q->slots[i].sample) {
			gst_sample_unref(q->slots[i].sample);
			q->slots[i].sample = NULL;
		}
	}
	g_mutex_unlock(&q->lock);
	g_free(q->slots);
	q->slots = NULL;
	g_mutex_clear(&q->lock);
}

static bool hub_spsc_queues_all_empty_locked(gst_master_pipeline_t *hub)
{
	for (int t = 0; t < HUB_TRACK_COUNT; t++) {
		g_mutex_lock(&hub->tracks[t].queue.lock);
		size_t len = hub->tracks[t].queue.ctrl.len;
		g_mutex_unlock(&hub->tracks[t].queue.lock);
		if (len > 0)
			return false;
	}
	return true;
}

static void hub_spsc_enqueue(gst_master_pipeline_t *hub, hub_track_t track, GstSample *sample, uint64_t cb_enter_ns)
{
	if (!hub || !sample || track >= HUB_TRACK_COUNT) {
		if (sample) gst_sample_unref(sample);
		return;
	}

	hub_spsc_queue_t *q = &hub->tracks[track].queue;
	if (!q->slots) {
		gst_sample_unref(sample);
		return;
	}

	uint64_t now = hub_now_ns();
	GstSample *evicted = NULL;
	bool did_evict = false;
	size_t evicted_idx = 0;

	g_mutex_lock(&q->lock);
	size_t slot = hub_ring_ctrl_push(&q->ctrl, &did_evict, &evicted_idx);
	if (did_evict) {
		evicted = q->slots[evicted_idx].sample;
		q->slots[evicted_idx].sample = NULL;
	}
	q->slots[slot].sample = sample;
	q->slots[slot].enqueue_ts_ns = now;
	g_mutex_unlock(&q->lock);

	/* Unref evicted sample OUTSIDE leaf lock */
	if (evicted) {
		if (track == HUB_TRACK_OPUS || track == HUB_TRACK_AAC) {
			GstBuffer *ebuf = gst_sample_get_buffer(evicted);
			uint64_t edur = (ebuf && GST_CLOCK_TIME_IS_VALID(GST_BUFFER_DURATION(ebuf)))
				? GST_BUFFER_DURATION(ebuf) : 0;
			int at = (track == HUB_TRACK_OPUS) ? HUB_AUDIO_OPUS : HUB_AUDIO_AAC;
			g_mutex_lock(&hub->pts_mutex);
			hub->audio_pts[at].drop_count++;
			hub->audio_pts[at].dropped_duration_ns += edur;
			hub->audio_pts[at].need_discont = true;
			g_mutex_unlock(&hub->pts_mutex);
		}
		gst_sample_unref(evicted);
	}

	/* Lost-wakeup-safe dispatcher signal */
	g_mutex_lock(&hub->dispatch_mutex);
	hub->dispatch_wake_pending = true;
	g_cond_signal(&hub->dispatch_cond);
	g_mutex_unlock(&hub->dispatch_mutex);

	if (track == HUB_TRACK_VIDEO) {
		uint64_t enq_ns = hub_now_ns();
		if (enq_ns >= cb_enter_ns) {
			g_mutex_lock(&hub->dispatch_mutex);
			hub_latency_stats_record(&hub->enqueue_latency, enq_ns - cb_enter_ns);
			g_mutex_unlock(&hub->dispatch_mutex);
		}
	}
}

/* --- Master appsink new_sample callback (single producer per SPSC queue) --- */

typedef struct {
	gst_master_pipeline_t *hub;
	hub_track_t            track;
	bool                   has_dropped_prop;
} hub_appsink_ctx_t;

static GstFlowReturn master_appsink_new_sample(GstAppSink *appsink, gpointer user_data)
{
	uint64_t cb_enter_ns = hub_now_ns();
	hub_appsink_ctx_t *ctx = (hub_appsink_ctx_t *)user_data;
	if (!ctx || !ctx->hub)
		return GST_FLOW_OK;

	gst_master_pipeline_t *hub = ctx->hub;
	if (g_atomic_int_get(&hub->destroying))
		return GST_FLOW_FLUSHING;

	GstSample *sample = gst_app_sink_pull_sample(appsink);
	if (!sample)
		return GST_FLOW_OK;

	/* Compare GstAppSink "dropped" property (GStreamer 1.28+) delta on every new_sample() */
	guint64 dropped_now = 0;
	if (ctx->has_dropped_prop)
		g_object_get(G_OBJECT(appsink), "dropped", &dropped_now, NULL);
	hub_track_state_t *ts = &hub->tracks[ctx->track];
	if (dropped_now > ts->last_appsink_dropped) {
		uint64_t delta = dropped_now - ts->last_appsink_dropped;
		ts->last_appsink_dropped = dropped_now;
		ts->appsink_dropped_delta += delta;
		if (ctx->track == HUB_TRACK_VIDEO) {
			g_atomic_int_set(&hub->master_waiting_for_idr, 1);
			if (hub->idr_wait_start_ns == 0)
				hub->idr_wait_start_ns = cb_enter_ns;
			gst_master_pipeline_request_keyframe(hub);
		} else {
			int at = (ctx->track == HUB_TRACK_OPUS) ? HUB_AUDIO_OPUS : HUB_AUDIO_AAC;
			g_mutex_lock(&hub->pts_mutex);
			hub->audio_pts[at].drop_count += delta;
			hub->audio_pts[at].need_discont = true;
			g_mutex_unlock(&hub->pts_mutex);
		}
	}

	hub_spsc_enqueue(hub, ctx->track, sample, cb_enter_ns);
	return GST_FLOW_OK;
}

static void hub_appsink_ctx_destroy(gpointer user_data)
{
	g_free(user_data);
}

static void attach_master_appsink_callbacks(gst_master_pipeline_t *hub, hub_track_t track, GstElement *appsink)
{
	if (!hub || !appsink) return;
	hub_appsink_ctx_t *ctx = g_new0(hub_appsink_ctx_t, 1);
	ctx->hub = hub;
	ctx->track = track;
	ctx->has_dropped_prop = (g_object_class_find_property(G_OBJECT_GET_CLASS(appsink), "dropped") != NULL);
	GstAppSinkCallbacks cbs = { 0 };
	cbs.new_sample = master_appsink_new_sample;
	gst_app_sink_set_callbacks(GST_APP_SINK(appsink), &cbs, ctx, hub_appsink_ctx_destroy);
}

/* --- Immutable pipe_gen Bus Watch for Master Pipelines --- */

typedef struct {
	gst_master_pipeline_t *hub;
	hub_track_t            track;
	uint64_t               pipe_gen;
} hub_bus_watch_ctx_t;

static gboolean master_track_bus_watch(GstBus *bus, GstMessage *msg, gpointer user_data)
{
	UNUSED_PARAMETER(bus);
	hub_bus_watch_ctx_t *ctx = (hub_bus_watch_ctx_t *)user_data;
	if (!ctx || !ctx->hub)
		return G_SOURCE_REMOVE;

	gst_master_pipeline_t *hub = ctx->hub;
	GstMessageType mtype = GST_MESSAGE_TYPE(msg);

	if (mtype == GST_MESSAGE_ERROR) {
		GError *err = NULL;
		gchar *dbg = NULL;
		gst_message_parse_error(msg, &err, &dbg);

		g_mutex_lock(&hub->state_mutex);
		hub_track_state_t *ts = &hub->tracks[ctx->track];
		if (ctx->pipe_gen == ts->pipe_gen) {
			blog(LOG_ERROR, "[obs-gstreamer-master] Master '%s' pipeline ERROR (gen=%" G_GUINT64_FORMAT "): %s (debug: %s)",
				hub_track_name(ctx->track), ctx->pipe_gen,
				err ? err->message : "unknown", dbg ? dbg : "none");
			hub_state_ctrl_on_bus_error(&ts->ctrl, ctx->pipe_gen);
			if (ctx->track == HUB_TRACK_VIDEO)
				g_atomic_int_set(&hub->pipeline_failed, 1);
			master_wake_state_worker_locked(hub, ctx->track);
		}
		g_mutex_unlock(&hub->state_mutex);

		g_clear_error(&err);
		g_free(dbg);
	} else if (mtype == GST_MESSAGE_ASYNC_DONE || mtype == GST_MESSAGE_STATE_CHANGED) {
		if (mtype == GST_MESSAGE_STATE_CHANGED) {
			g_mutex_lock(&hub->state_mutex);
			GstElement *pipe_ptr = hub->tracks[ctx->track].pipe;
			bool match = (ctx->pipe_gen == hub->tracks[ctx->track].pipe_gen &&
			              pipe_ptr && GST_MESSAGE_SRC(msg) == GST_OBJECT(pipe_ptr));
			if (match)
				master_wake_state_worker_locked(hub, ctx->track);
			g_mutex_unlock(&hub->state_mutex);
		} else {
			g_mutex_lock(&hub->state_mutex);
			if (ctx->pipe_gen == hub->tracks[ctx->track].pipe_gen)
				master_wake_state_worker_locked(hub, ctx->track);
			g_mutex_unlock(&hub->state_mutex);
		}
	}

	return G_SOURCE_CONTINUE;
}

static void attach_master_bus_watch(gst_master_pipeline_t *hub, hub_track_t track, GstElement *pipe, uint64_t pipe_gen)
{
	if (!hub || !pipe || !hub->hub_main_ctx) return;
	GstBus *bus = gst_element_get_bus(pipe);
	if (!bus) return;

	GSource *src = gst_bus_create_watch(bus);
	hub_bus_watch_ctx_t *ctx = g_new0(hub_bus_watch_ctx_t, 1);
	ctx->hub = hub;
	ctx->track = track;
	ctx->pipe_gen = pipe_gen;
	g_source_set_callback(src, (GSourceFunc)master_track_bus_watch, ctx, g_free);
	g_source_attach(src, hub->hub_main_ctx);

	g_mutex_lock(&hub->state_mutex);
	if (hub->tracks[track].bus_source) {
		g_source_destroy(hub->tracks[track].bus_source);
		g_source_unref(hub->tracks[track].bus_source);
	}
	hub->tracks[track].bus_source = src;
	g_mutex_unlock(&hub->state_mutex);

	gst_object_unref(bus);
}

/* --- Hub GMainContext Thread --- */

static gpointer hub_main_loop_thread(gpointer data)
{
	gst_master_pipeline_t *hub = (gst_master_pipeline_t *)data;
	g_main_context_push_thread_default(hub->hub_main_ctx);
	g_main_loop_run(hub->hub_main_loop);
	g_main_context_pop_thread_default(hub->hub_main_ctx);
	return NULL;
}

/* --- On-Demand Audio Master Pipelines (Opus & AAC) --- */

static bool create_audio_master_pipeline(gst_master_pipeline_t *hub, hub_track_t track)
{
	if (!hub || (track != HUB_TRACK_OPUS && track != HUB_TRACK_AAC))
		return false;

	struct obs_audio_info oai;
	if (!obs_get_audio_info(&oai)) {
		blog(LOG_WARNING, "[obs-gstreamer-master] OBS audio info unavailable for %s master pipeline",
			hub_track_name(track));
		return false;
	}
	uint32_t sample_rate = oai.samples_per_sec > 0 ? oai.samples_per_sec : 48000;
	uint32_t channels = (uint32_t)get_audio_channels(oai.speakers);
	if (channels == 0) channels = 2;

	gchar *desc = NULL;
	const char *chosen_enc = NULL;
	if (track == HUB_TRACK_OPUS) {
		if (!gst_master_pipeline_element_available("opusenc")) {
			blog(LOG_ERROR, "[obs-gstreamer-master] opusenc unavailable; Opus master pipeline cannot start");
			return false;
		}
		chosen_enc = "opusenc";
		desc = g_strdup_printf(
			"appsrc name=audio_appsrc is-live=true format=GST_FORMAT_TIME do-timestamp=false block=false "
			"leaky-type=downstream min-latency=0 max-bytes=0 max-time=0 max-buffers=16 "
			"caps=\"audio/x-raw,format=F32LE,layout=interleaved,rate=%u,channels=%u\" ! "
			"audioconvert ! audioresample ! "
			"opusenc bitrate=128000 frame-size=20 audio-type=generic ! "
			"audio/x-opus ! "
			"appsink name=audio_appsink sync=false emit-signals=false leaky-type=downstream max-buffers=4",
			sample_rate, channels);
	} else {
		chosen_enc = gst_master_pipeline_select_aac_encoder();
		if (!chosen_enc) {
			blog(LOG_ERROR, "[obs-gstreamer-master] No AAC encoder available (tried fdkaacenc, avenc_aac, voaacenc)");
			return false;
		}
		if (!gst_master_pipeline_element_available("aacparse")) {
			blog(LOG_ERROR, "[obs-gstreamer-master] aacparse unavailable; AAC master pipeline cannot start");
			return false;
		}
		desc = g_strdup_printf(
			"appsrc name=audio_appsrc is-live=true format=GST_FORMAT_TIME do-timestamp=false block=false "
			"leaky-type=downstream min-latency=0 max-bytes=0 max-time=0 max-buffers=16 "
			"caps=\"audio/x-raw,format=F32LE,layout=interleaved,rate=%u,channels=%u\" ! "
			"audioconvert ! audioresample ! "
			"%s bitrate=128000 ! aacparse ! "
			"audio/x-aac,stream-format=raw ! "
			"appsink name=audio_appsink sync=false emit-signals=false leaky-type=downstream max-buffers=4",
			sample_rate, channels, chosen_enc);
	}

	GError *err = NULL;
	GstElement *pipe = gstreamer_parse_launch_checked(desc, &err);
	g_free(desc);
	if (err || !pipe) {
		blog(LOG_ERROR, "[obs-gstreamer-master] Failed to create %s master pipeline: %s",
			hub_track_name(track), err ? err->message : "parse error");
		g_clear_error(&err);
		if (pipe) gst_object_unref(pipe);
		return false;
	}

	GstElement *asrc = gst_bin_get_by_name(GST_BIN(pipe), "audio_appsrc");
	GstElement *asink = gst_bin_get_by_name(GST_BIN(pipe), "audio_appsink");
	if (!asrc || !asink) {
		if (asrc) gst_object_unref(asrc);
		if (asink) gst_object_unref(asink);
		gst_object_unref(pipe);
		return false;
	}

	if (hub->clock)
		gst_pipeline_use_clock(GST_PIPELINE(pipe), hub->clock);

	attach_master_appsink_callbacks(hub, track, asink);

	g_mutex_lock(&hub->state_mutex);
	hub_track_state_t *ts = &hub->tracks[track];
	ts->pipe_gen++;
	ts->encoder_gen++;
	ts->ctrl.pipe_gen = ts->pipe_gen;
	ts->pipe = pipe;
	ts->appsrc = asrc;
	ts->appsink = asink;
	g_free(ts->selected_encoder);
	ts->selected_encoder = g_strdup(chosen_enc);
	uint64_t pgen = ts->pipe_gen;
	g_mutex_unlock(&hub->state_mutex);

	attach_master_bus_watch(hub, track, pipe, pgen);

	g_mutex_lock(&hub->pts_mutex);
	hub->audio_sample_rate = sample_rate;
	hub->audio_channels = channels;
	g_mutex_unlock(&hub->pts_mutex);

	blog(LOG_INFO, "[obs-gstreamer-master] Created on-demand %s master pipeline (encoder=%s, %u Hz, %u ch)",
		hub_track_name(track), chosen_enc, sample_rate, channels);
	return true;
}

static void push_obs_audio_to_track(gst_master_pipeline_t *hub, hub_track_t track,
                                    struct audio_data *frame, uint32_t sample_rate,
                                    uint32_t channels, uint64_t mapped_pts, uint32_t trim_frames)
{
	if (!hub || !frame || trim_frames >= frame->frames)
		return;

	g_mutex_lock(&hub->state_mutex);
	hub_track_state_t *ts = &hub->tracks[track];
	if (ts->active_subs <= 0 || !ts->appsrc || g_atomic_int_get(&hub->destroying)) {
		g_mutex_unlock(&hub->state_mutex);
		return;
	}
	GstElement *asrc_ref = gst_object_ref(ts->appsrc);
	g_mutex_unlock(&hub->state_mutex);

	uint32_t out_frames = frame->frames - trim_frames;
	size_t total_size = (size_t)out_frames * (size_t)channels * sizeof(float);
	GstBuffer *buf = gst_buffer_new_allocate(NULL, total_size, NULL);
	if (!buf) {
		gst_object_unref(asrc_ref);
		return;
	}

	GstMapInfo map;
	if (gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
		float *dst = (float *)map.data;
		for (uint32_t f = trim_frames; f < frame->frames; f++) {
			for (uint32_t c = 0; c < channels; c++) {
				if (frame->data[c]) {
					const float *src = (const float *)frame->data[c];
					*dst++ = src[f];
				} else {
					*dst++ = 0.0f;
				}
			}
		}
		gst_buffer_unmap(buf, &map);
	}

	uint64_t dur = gst_util_uint64_scale_int(out_frames, GST_SECOND, sample_rate);
	bool need_discont = false;
	int at = (track == HUB_TRACK_OPUS) ? HUB_AUDIO_OPUS : HUB_AUDIO_AAC;
	g_mutex_lock(&hub->pts_mutex);
	uint64_t final_pts = hub_audio_clamp_pts(&hub->audio_pts[at], mapped_pts, dur, &need_discont);
	g_mutex_unlock(&hub->pts_mutex);

	GST_BUFFER_PTS(buf) = final_pts;
	GST_BUFFER_DTS(buf) = final_pts;
	GST_BUFFER_DURATION(buf) = dur;
	if (need_discont)
		GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DISCONT);

	gst_app_src_push_buffer(GST_APP_SRC(asrc_ref), buf);
	gst_object_unref(asrc_ref);
}

static void hub_obs_audio_callback(void *param, size_t mix_idx, struct audio_data *frame)
{
	UNUSED_PARAMETER(mix_idx);
	gst_master_pipeline_t *hub = (gst_master_pipeline_t *)param;
	if (!hub || !frame || frame->frames == 0 || g_atomic_int_get(&hub->destroying))
		return;

	/* Fast early return when both audio counts == 0 */
	g_mutex_lock(&hub->state_mutex);
	bool need_opus = (hub->tracks[HUB_TRACK_OPUS].active_subs > 0);
	bool need_aac = (hub->tracks[HUB_TRACK_AAC].active_subs > 0);
	g_mutex_unlock(&hub->state_mutex);
	if (!need_opus && !need_aac)
		return;

	struct obs_audio_info oai;
	if (!obs_get_audio_info(&oai) || oai.samples_per_sec == 0)
		return;
	uint32_t channels = (uint32_t)get_audio_channels(oai.speakers);
	if (channels == 0) return;

	g_mutex_lock(&hub->pts_mutex);
	if (!hub->has_first_pts) {
		g_mutex_unlock(&hub->pts_mutex);
		return;
	}
	uint64_t first_obs = hub->first_obs_pts;
	uint64_t base_rt = hub->gst_base_running_time;
	if (!hub->audio_domain_checked && hub->last_obs_video_ts_ns > 0 && frame->timestamp > 0) {
		int64_t diff = (int64_t)hub->last_obs_video_ts_ns - (int64_t)frame->timestamp;
		/* If > 10s divergence, apply domain offset conversion; otherwise shared OBS monotonic clock */
		hub->audio_domain_offset_ns = (diff > 10000000000LL || diff < -10000000000LL) ? diff : 0;
		hub->audio_domain_checked = true;
		if (hub->audio_domain_offset_ns != 0) {
			blog(LOG_WARNING, "[obs-gstreamer-master] OBS audio/video timestamp domains diverged by %" G_GINT64_FORMAT " ns; applying offset",
				hub->audio_domain_offset_ns);
		}
	}
	int64_t domain_off = hub->audio_domain_offset_ns;
	g_mutex_unlock(&hub->pts_mutex);

	uint64_t audio_ts = (uint64_t)((int64_t)frame->timestamp + domain_off);
	uint64_t mapped_pts = 0;
	uint32_t trim_frames = 0;
	if (audio_ts < first_obs) {
		uint64_t delta_ns = first_obs - audio_ts;
		trim_frames = hub_pcm_trim_frames_ceil(delta_ns, oai.samples_per_sec, frame->frames);
		if (trim_frames >= frame->frames)
			return;
		mapped_pts = base_rt;
	} else {
		mapped_pts = base_rt + (audio_ts - first_obs);
	}

	if (need_opus)
		push_obs_audio_to_track(hub, HUB_TRACK_OPUS, frame, oai.samples_per_sec, channels, mapped_pts, trim_frames);
	if (need_aac)
		push_obs_audio_to_track(hub, HUB_TRACK_AAC, frame, oai.samples_per_sec, channels, mapped_pts, trim_frames);
}

static void hub_ensure_obs_audio_connected(gst_master_pipeline_t *hub)
{
	if (!hub || g_atomic_int_get(&hub->destroying)) return;
	g_mutex_lock(&hub->pts_mutex);
	bool already = hub->obs_audio_connected;
	if (!already)
		hub->obs_audio_connected = true;
	g_mutex_unlock(&hub->pts_mutex);
	if (already) return;

	audio_t *audio = obs_get_audio();
	if (!audio) return;
	struct obs_audio_info oai;
	if (!obs_get_audio_info(&oai)) return;

	struct audio_convert_info conv;
	memset(&conv, 0, sizeof(conv));
	conv.samples_per_sec = oai.samples_per_sec;
	conv.format = AUDIO_FORMAT_FLOAT_PLANAR;
	conv.speakers = oai.speakers;
	audio_output_connect(audio, 0, &conv, hub_obs_audio_callback, hub);
	blog(LOG_INFO, "[obs-gstreamer-master] Connected on-demand OBS raw audio tap (%u Hz)", oai.samples_per_sec);
}

static void hub_disconnect_obs_audio(gst_master_pipeline_t *hub)
{
	if (!hub) return;
	g_mutex_lock(&hub->pts_mutex);
	bool connected = hub->obs_audio_connected;
	hub->obs_audio_connected = false;
	g_mutex_unlock(&hub->pts_mutex);
	if (!connected) return;

	audio_t *audio = obs_get_audio();
	if (audio)
		audio_output_disconnect(audio, 0, hub_obs_audio_callback, hub);
}

/* --- Single-Owner Event-Driven State Worker Thread --- */

static GstState hub_pstate_to_gst(hub_pstate_t s)
{
	switch (s) {
	case HUB_PSTATE_NULL:    return GST_STATE_NULL;
	case HUB_PSTATE_READY:   return GST_STATE_READY;
	case HUB_PSTATE_PAUSED:  return GST_STATE_PAUSED;
	case HUB_PSTATE_PLAYING: return GST_STATE_PLAYING;
	default:                 return GST_STATE_PAUSED;
	}
}

static hub_pstate_t gst_to_hub_pstate(GstState s)
{
	switch (s) {
	case GST_STATE_NULL:    return HUB_PSTATE_NULL;
	case GST_STATE_READY:   return HUB_PSTATE_READY;
	case GST_STATE_PAUSED:  return HUB_PSTATE_PAUSED;
	case GST_STATE_PLAYING: return HUB_PSTATE_PLAYING;
	default:                return HUB_PSTATE_PAUSED;
	}
}

static bool any_track_wake_pending_locked(gst_master_pipeline_t *hub)
{
	for (int t = 0; t < HUB_TRACK_COUNT; t++) {
		if (hub->tracks[t].state_wake_pending)
			return true;
	}
	return false;
}

static gpointer master_state_worker_thread(gpointer data)
{
	gst_master_pipeline_t *hub = (gst_master_pipeline_t *)data;
	while (true) {
		g_mutex_lock(&hub->state_mutex);
		while (!hub->state_stop && !any_track_wake_pending_locked(hub)) {
			g_cond_wait(&hub->state_cond, &hub->state_mutex);
		}
		if (hub->state_stop) {
			g_mutex_unlock(&hub->state_mutex);
			break;
		}

		for (int t = 0; t < HUB_TRACK_COUNT; t++) {
			hub_track_state_t *ts = &hub->tracks[t];
			if (!ts->state_wake_pending)
				continue;

			uint64_t req_gen = ts->ctrl.state_generation;
			GstElement *pipe_ref = ts->pipe ? gst_object_ref(ts->pipe) : NULL;
			bool need_create_audio = (!pipe_ref && (t == HUB_TRACK_OPUS || t == HUB_TRACK_AAC) &&
			                          ts->active_subs > 0 && !ts->ctrl.pipeline_failed);
			ts->state_wake_pending = false;
			g_mutex_unlock(&hub->state_mutex);

			if (need_create_audio) {
				if (!create_audio_master_pipeline(hub, (hub_track_t)t)) {
					g_mutex_lock(&hub->state_mutex);
					ts->ctrl.pipeline_failed = true;
					continue;
				}
				g_mutex_lock(&hub->state_mutex);
				pipe_ref = ts->pipe ? gst_object_ref(ts->pipe) : NULL;
				g_mutex_unlock(&hub->state_mutex);
			}

			if (!pipe_ref) {
				g_mutex_lock(&hub->state_mutex);
				continue;
			}

			/* Unlocked single non-blocking query + conditional set_state loop (NO busy-loop!) */
			bool set_failed = false;
			bool notify = false;
			bool notify_active = false;
			gst_master_state_cb cb = NULL;
			gpointer ud = NULL;

			for (int iter = 0; iter < 4; iter++) {
				GstState cur = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
				gst_element_get_state(pipe_ref, &cur, &pend, 0);
				bool has_pend = (pend != GST_STATE_VOID_PENDING);

				bool do_set = false;
				bool new_epoch = false;
				hub_pstate_t target = HUB_PSTATE_PAUSED;

				g_mutex_lock(&hub->state_mutex);
				bool park = hub_state_ctrl_reconcile(
					&ts->ctrl,
					req_gen,
					gst_to_hub_pstate(cur),
					has_pend,
					gst_to_hub_pstate(pend),
					set_failed,
					&do_set,
					&target,
					&new_epoch);
				if (t == HUB_TRACK_VIDEO && new_epoch) {
					cb = hub->state_cb;
					ud = hub->state_user_data;
					notify = (cb != NULL);
					notify_active = true;
				} else if (t == HUB_TRACK_VIDEO && !has_pend && cur == GST_STATE_PAUSED && ts->active_subs == 0) {
					cb = hub->state_cb;
					ud = hub->state_user_data;
					notify = (cb != NULL);
					notify_active = false;
				}
				req_gen = ts->ctrl.state_generation;
				g_mutex_unlock(&hub->state_mutex);

				if (park || !do_set)
					break;

				GstStateChangeReturn ret = gst_element_set_state(pipe_ref, hub_pstate_to_gst(target));
				set_failed = (ret == GST_STATE_CHANGE_FAILURE);
				blog(set_failed ? LOG_ERROR : LOG_INFO,
					"[obs-gstreamer-master] State worker set_state(%s -> %s) = %s",
					hub_track_name((hub_track_t)t),
					gst_element_state_get_name(hub_pstate_to_gst(target)),
					gst_element_state_change_return_get_name(ret));

				/* Single unlocked non-blocking get_state() after set_state(); if ASYNC, next iter parks on cond */
				GstState q_cur = GST_STATE_VOID_PENDING, q_pend = GST_STATE_VOID_PENDING;
				gst_element_get_state(pipe_ref, &q_cur, &q_pend, 0);
				if (q_pend != GST_STATE_VOID_PENDING) {
					g_mutex_lock(&hub->state_mutex);
					bool stale_diff = (req_gen != ts->ctrl.state_generation);
					ts->ctrl.pending_async = true;
					ts->ctrl.pending_target = gst_to_hub_pstate(q_pend);
					ts->state_wake_pending = false;
					g_mutex_unlock(&hub->state_mutex);
					if (!stale_diff)
						break;
				}
			}

			gst_object_unref(pipe_ref);
			if (notify && cb)
				cb(notify_active, ud);

			g_mutex_lock(&hub->state_mutex);
		}
		g_mutex_unlock(&hub->state_mutex);
	}
	return NULL;
}

/* --- Non-Double-Counted Teardown Worker Pool --- */

typedef struct {
	hub_td_job_t          job;
	char                 *name;
	GstElement           *branch_pipe;
	GstElement           *video_appsrc;
	GstElement           *audio_appsrc;
	gst_hub_subscriber_t *sub;
	bool                  finalize_eos;
} hub_teardown_bundle_t;

static void teardown_bundle_unref_all(hub_teardown_bundle_t *b)
{
	if (!b) return;
	if (b->sub) {
		g_mutex_lock(&b->sub->lock);
		b->sub->video_appsrc = NULL;
		b->sub->audio_appsrc = NULL;
		g_mutex_unlock(&b->sub->lock);
		gst_hub_subscriber_unref(b->sub);
		b->sub = NULL;
	}
	if (b->video_appsrc) {
		gst_object_unref(b->video_appsrc);
		b->video_appsrc = NULL;
	}
	if (b->audio_appsrc) {
		gst_object_unref(b->audio_appsrc);
		b->audio_appsrc = NULL;
	}
	if (b->branch_pipe) {
		gst_object_unref(b->branch_pipe);
		b->branch_pipe = NULL;
	}
	g_free(b->name);
	b->name = NULL;
}

static gpointer hub_teardown_worker_thread(gpointer data)
{
	gst_master_pipeline_t *hub = (gst_master_pipeline_t *)data;
	while (true) {
		g_mutex_lock(&hub->teardown_mutex);
		while (!hub->teardown_stop && g_queue_is_empty(hub->teardown_queue)) {
			g_cond_wait(&hub->teardown_cond, &hub->teardown_mutex);
		}
		if (hub->teardown_stop && g_queue_is_empty(hub->teardown_queue)) {
			g_mutex_unlock(&hub->teardown_mutex);
			break;
		}
		hub_teardown_bundle_t *b = (hub_teardown_bundle_t *)g_queue_pop_head(hub->teardown_queue);
		if (!b) {
			g_mutex_unlock(&hub->teardown_mutex);
			continue;
		}
		if (!hub_td_budget_start_run(&hub->td_budget, &b->job)) {
			g_queue_push_head(hub->teardown_queue, b);
			g_cond_wait(&hub->teardown_cond, &hub->teardown_mutex);
			g_mutex_unlock(&hub->teardown_mutex);
			continue;
		}
		bool shutting_down = hub->teardown_stop;
		g_mutex_unlock(&hub->teardown_mutex);

		uint64_t t_start = hub_now_ns();

		/* Step 6: Single-owner EOS wait (e.g. MKV) */
		if (b->finalize_eos && b->branch_pipe) {
			if (b->video_appsrc)
				gst_app_src_end_of_stream(GST_APP_SRC(b->video_appsrc));
			if (b->audio_appsrc)
				gst_app_src_end_of_stream(GST_APP_SRC(b->audio_appsrc));
			GstBus *bus = gst_element_get_bus(b->branch_pipe);
			if (bus) {
				GstClockTime wait_ns = shutting_down
					? (2 * GST_SECOND)
					: (GstClockTime)HUB_TEARDOWN_EOS_WAIT_NS;
				GstMessage *m = gst_bus_timed_pop_filtered(bus, wait_ns,
					(GstMessageType)(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
				if (m)
					gst_message_unref(m);
				else
					blog(LOG_WARNING, "[obs-gstreamer-master] EOS finalize wait timed out for branch '%s'",
						b->name ? b->name : "branch");
				gst_object_unref(bus);
			}
		}

		/* Step 7: Blocking set_state(NULL) + confirm cur == NULL */
		GstState cur = GST_STATE_NULL;
		GstStateChangeReturn ret = GST_STATE_CHANGE_SUCCESS;
		if (b->branch_pipe) {
			ret = gst_element_set_state(b->branch_pipe, GST_STATE_NULL);
			GstState pend = GST_STATE_VOID_PENDING;
			if (ret == GST_STATE_CHANGE_ASYNC)
				gst_element_get_state(b->branch_pipe, &cur, &pend, 2 * GST_SECOND);
			else
				gst_element_get_state(b->branch_pipe, &cur, &pend, 0);
		}

		uint64_t elapsed_ms = (hub_now_ns() - t_start) / 1000000ULL;
		if (ret == GST_STATE_CHANGE_FAILURE || cur != GST_STATE_NULL) {
			/* Transition RUNNING -> STUCK_REAPER (keeps retained_bundles, frees worker slot) */
			blog(LOG_ERROR, "[obs-gstreamer-master] Branch '%s' stuck in state %s (ret=%s); retaining in STUCK_REAPER",
				b->name ? b->name : "branch",
				gst_element_state_get_name(cur),
				gst_element_state_change_return_get_name(ret));
			g_mutex_lock(&hub->teardown_mutex);
			hub_td_budget_mark_stuck_reaper(&hub->td_budget, &b->job);
			if (elapsed_ms > hub->max_teardown_ms)
				hub->max_teardown_ms = elapsed_ms;
			if (hub->stuck_reaper_list)
				g_ptr_array_add(hub->stuck_reaper_list, b);
			g_cond_broadcast(&hub->teardown_cond);
			g_mutex_unlock(&hub->teardown_mutex);
			continue;
		}

		/* Step 8: Final unrefs ONLY when cur == GST_STATE_NULL */
		teardown_bundle_unref_all(b);

		g_mutex_lock(&hub->teardown_mutex);
		hub_td_budget_mark_done(&hub->td_budget, &b->job);
		if (elapsed_ms > hub->max_teardown_ms)
			hub->max_teardown_ms = elapsed_ms;
		g_cond_broadcast(&hub->teardown_cond);
		g_mutex_unlock(&hub->teardown_mutex);
		g_free(b);
	}
	return NULL;
}

bool gst_master_pipeline_submit_teardown(
	gst_master_pipeline_t *hub,
	const char *name,
	GstElement *branch_pipe,
	GstElement *video_appsrc,
	GstElement *audio_appsrc,
	gst_hub_subscriber_t *sub,
	bool finalize_eos)
{
	if (!hub) {
		if (sub) gst_hub_subscriber_unref(sub);
		if (video_appsrc) gst_object_unref(video_appsrc);
		if (audio_appsrc) gst_object_unref(audio_appsrc);
		if (branch_pipe) {
			gst_element_set_state(branch_pipe, GST_STATE_NULL);
			gst_object_unref(branch_pipe);
		}
		return false;
	}

	hub_teardown_bundle_t *b = g_new0(hub_teardown_bundle_t, 1);
	b->name = g_strdup(name ? name : "branch");
	b->branch_pipe = branch_pipe;
	b->video_appsrc = video_appsrc;
	b->audio_appsrc = audio_appsrc;
	b->sub = sub;
	b->finalize_eos = finalize_eos;

	g_mutex_lock(&hub->teardown_mutex);
	bool admitted = hub_td_budget_reserve(&hub->td_budget, &b->job);
	if (!admitted) {
		bool shutting_down = hub->teardown_stop || (g_atomic_int_get(&hub->destroying) != 0);
		if (shutting_down && hub->shutdown_overflow_list) {
			/* Table §3.3 Case 5: park in shutdown-overflow retained list (never force-unref) */
			hub->td_budget.overflow_count++;
			g_ptr_array_add(hub->shutdown_overflow_list, b);
			blog(LOG_ERROR, "[obs-gstreamer-master] Teardown pool full at shutdown; parking '%s' in overflow list",
				b->name);
			g_mutex_unlock(&hub->teardown_mutex);
			return false;
		}
		g_mutex_unlock(&hub->teardown_mutex);
		blog(LOG_ERROR, "[obs-gstreamer-master] Teardown pool full (retained=%d hung=%d); rejecting '%s'",
			hub->td_budget.retained_bundles, hub->td_budget.hung_worker_count, b->name);
		teardown_bundle_unref_all(b);
		g_free(b);
		return false;
	}

	if (!hub->teardown_queue) {
		hub_td_budget_rollback(&hub->td_budget, &b->job);
		g_mutex_unlock(&hub->teardown_mutex);
		teardown_bundle_unref_all(b);
		g_free(b);
		return false;
	}

	g_queue_push_tail(hub->teardown_queue, b);
	g_cond_signal(&hub->teardown_cond);
	g_mutex_unlock(&hub->teardown_mutex);
	return true;
}

/* --- Subscriber Lifecycle, Order-Independent Probe & Fair Dispatcher --- */

gst_hub_subscriber_t *gst_hub_subscriber_ref(gst_hub_subscriber_t *sub)
{
	if (!sub) return NULL;
	g_atomic_int_inc(&sub->refcount);
	return sub;
}

void gst_hub_subscriber_unref(gst_hub_subscriber_t *sub)
{
	if (!sub || !g_atomic_int_dec_and_test(&sub->refcount))
		return;
	g_cond_clear(&sub->drain_cond);
	g_mutex_clear(&sub->lock);
	g_free(sub->name);
	if (sub->error_user_data_destroy && sub->error_user_data)
		sub->error_user_data_destroy(sub->error_user_data);
	g_free(sub);
}

/* appsrc src-pad probe: takes ONLY sub->lock (never blocks, tears down, or calls set_state) */
static GstPadProbeReturn sub_video_src_pad_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	UNUSED_PARAMETER(pad);
	gst_hub_subscriber_t *sub = (gst_hub_subscriber_t *)user_data;
	GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
	if (!sub || !buf)
		return GST_PAD_PROBE_OK;

	GstHubRecoveryMeta *rm = gst_buffer_get_hub_recovery_meta(buf);
	if (!rm)
		return GST_PAD_PROBE_OK;

	g_mutex_lock(&sub->lock);
	if (hub_recov_on_probe(&sub->recov, rm->branch_gen, rm->recovery_token)) {
		blog(LOG_INFO, "[obs-gstreamer-master] Subscriber '%s' recovery IDR confirmed by probe (token=%" G_GUINT64_FORMAT ")",
			sub->name ? sub->name : "sub", rm->recovery_token);
	}
	g_mutex_unlock(&sub->lock);
	return GST_PAD_PROBE_OK;
}

static void hub_update_track_counts(gst_master_pipeline_t *hub,
                                    int dv, int d_opus, int d_aac)
{
	if (!hub || (dv == 0 && d_opus == 0 && d_aac == 0)) return;

	g_mutex_lock(&hub->state_mutex);
	if (dv != 0) {
		int next = hub->tracks[HUB_TRACK_VIDEO].active_subs + dv;
		if (next < 0) next = 0;
		int prev = hub->tracks[HUB_TRACK_VIDEO].active_subs;
		hub->tracks[HUB_TRACK_VIDEO].active_subs = next;
		g_atomic_int_set(&hub->active_destinations, next);
		hub_state_ctrl_on_active_changed(&hub->tracks[HUB_TRACK_VIDEO].ctrl, next);
		if (prev == 0 && next > 0 && !g_atomic_int_get(&hub->destroying)) {
			g_atomic_int_set(&hub->pipeline_failed, 0);
			g_atomic_int_set(&hub->master_waiting_for_idr, 1);
			hub->idr_wait_start_ns = hub_now_ns();
			g_mutex_lock(&hub->pts_mutex);
			hub->has_first_pts = false;
			g_atomic_int_set(&hub->has_first_pts_atomic, 0);
			g_atomic_int_set(&hub->need_startup_keyframe, 1);
			hub->first_obs_pts = 0;
			hub->gst_base_running_time = 0;
			hub->last_pts = 0;
			hub->has_last_video_out_pts = false;
			hub->stream_epoch++;
			hub->epoch_reset_gen++;
			g_mutex_unlock(&hub->pts_mutex);
		} else if (prev > 0 && next == 0) {
			g_mutex_lock(&hub->pts_mutex);
			hub->has_first_pts = false;
			g_atomic_int_set(&hub->has_first_pts_atomic, 0);
			g_atomic_int_set(&hub->need_startup_keyframe, 0);
			g_mutex_unlock(&hub->pts_mutex);
		}
		master_wake_state_worker_locked(hub, HUB_TRACK_VIDEO);
	}
	if (d_opus != 0) {
		int next = hub->tracks[HUB_TRACK_OPUS].active_subs + d_opus;
		if (next < 0) next = 0;
		hub->tracks[HUB_TRACK_OPUS].active_subs = next;
		hub_state_ctrl_on_active_changed(&hub->tracks[HUB_TRACK_OPUS].ctrl, next);
		master_wake_state_worker_locked(hub, HUB_TRACK_OPUS);
	}
	if (d_aac != 0) {
		int next = hub->tracks[HUB_TRACK_AAC].active_subs + d_aac;
		if (next < 0) next = 0;
		hub->tracks[HUB_TRACK_AAC].active_subs = next;
		hub_state_ctrl_on_active_changed(&hub->tracks[HUB_TRACK_AAC].ctrl, next);
		master_wake_state_worker_locked(hub, HUB_TRACK_AAC);
	}
	g_mutex_unlock(&hub->state_mutex);
}

gst_hub_subscriber_t *gst_master_pipeline_attach_subscriber(
	gst_master_pipeline_t *hub,
	const char *name,
	GstElement *video_appsrc,
	GstElement *audio_appsrc,
	hub_pts_mode_t pts_mode,
	hub_sub_audio_mode_t audio_mode,
	bool start_active,
	gst_hub_sub_error_cb error_cb,
	gpointer error_user_data,
	GDestroyNotify error_destroy)
{
	if (!hub || g_atomic_int_get(&hub->destroying)) {
		if (error_destroy && error_user_data)
			error_destroy(error_user_data);
		return NULL;
	}

	gst_hub_subscriber_t *sub = g_new0(gst_hub_subscriber_t, 1);
	g_atomic_int_set(&sub->refcount, 1); /* caller ref */
	sub->hub = hub;
	sub->name = g_strdup(name ? name : "sub");
	g_mutex_init(&sub->lock);
	g_cond_init(&sub->drain_cond);
	sub->pts_mode = pts_mode;
	sub->audio_mode = audio_appsrc ? audio_mode : HUB_SUB_AUDIO_NONE;
	sub->wants_video = (video_appsrc != NULL);
	sub->video_appsrc = video_appsrc ? gst_object_ref(video_appsrc) : NULL;
	sub->audio_appsrc = audio_appsrc ? gst_object_ref(audio_appsrc) : NULL;
	hub_recov_init(&sub->recov, 1);
	hub_push_budget_init(&sub->push_budget);
	hub_latency_stats_init(&sub->push_latency);
	sub->error_cb = error_cb;
	sub->error_user_data = error_user_data;
	sub->error_user_data_destroy = error_destroy;

	if (sub->video_appsrc) {
		GstPad *src_pad = gst_element_get_static_pad(sub->video_appsrc, "src");
		if (src_pad) {
			sub->video_probe_id = gst_pad_add_probe(
				src_pad,
				GST_PAD_PROBE_TYPE_BUFFER,
				sub_video_src_pad_probe,
				gst_hub_subscriber_ref(sub),
				(GDestroyNotify)gst_hub_subscriber_unref);
			gst_object_unref(src_pad);
		}
	}

	if (sub->audio_mode != HUB_SUB_AUDIO_NONE)
		hub_ensure_obs_audio_connected(hub);

	g_mutex_lock(&hub->sub_mutex);
	sub->active = start_active;
	if (!hub->subscribers)
		hub->subscribers = g_ptr_array_new();
	g_ptr_array_add(hub->subscribers, gst_hub_subscriber_ref(sub)); /* list ref */
	g_mutex_unlock(&hub->sub_mutex);

	if (start_active) {
		/* Strict lock hierarchy: call hub_update_track_counts OUTSIDE sub_mutex */
		hub_update_track_counts(
			hub,
			sub->wants_video ? 1 : 0,
			(sub->audio_mode == HUB_SUB_AUDIO_OPUS) ? 1 : 0,
			(sub->audio_mode == HUB_SUB_AUDIO_AAC) ? 1 : 0);
		if (sub->wants_video)
			gst_master_pipeline_request_keyframe(hub);
	}

	return sub;
}

void gst_master_pipeline_set_subscriber_active(gst_master_pipeline_t *hub, gst_hub_subscriber_t *sub, bool active)
{
	if (!hub || !sub) return;

	bool changed = false;
	bool wants_video = false;
	hub_sub_audio_mode_t amode = HUB_SUB_AUDIO_NONE;
	g_mutex_lock(&hub->sub_mutex);
	if (!sub->detaching && !sub->quarantined && sub->active != active) {
		sub->active = active;
		changed = true;
		wants_video = sub->wants_video;
		amode = sub->audio_mode;
	}
	g_mutex_unlock(&hub->sub_mutex);

	if (changed) {
		int s = active ? 1 : -1;
		hub_update_track_counts(
			hub,
			wants_video ? s : 0,
			(amode == HUB_SUB_AUDIO_OPUS) ? s : 0,
			(amode == HUB_SUB_AUDIO_AAC) ? s : 0);
		g_mutex_lock(&sub->lock);
		hub_recov_invalidate(&sub->recov);
		sub->has_video_base = false;
		sub->has_audio_base = false;
		g_mutex_unlock(&sub->lock);
		if (active && wants_video)
			gst_master_pipeline_request_keyframe(hub);
	}
}

void gst_master_pipeline_detach_subscriber(gst_master_pipeline_t *hub, gst_hub_subscriber_t *sub)
{
	if (!sub) return;
	if (!hub) {
		gst_hub_subscriber_unref(sub);
		return;
	}

	bool removed = false;
	bool was_active = false;
	bool wants_video = false;
	hub_sub_audio_mode_t amode = HUB_SUB_AUDIO_NONE;

	g_mutex_lock(&hub->sub_mutex);
	if (!sub->detaching) {
		sub->detaching = true;
		was_active = sub->active;
		wants_video = sub->wants_video;
		amode = sub->audio_mode;
		sub->active = false;
		if (hub->subscribers) {
			for (guint i = 0; i < hub->subscribers->len; i++) {
				if (g_ptr_array_index(hub->subscribers, i) == sub) {
					g_ptr_array_remove_index(hub->subscribers, i);
					removed = true;
					break;
				}
			}
		}
	}
	/* Step 4: Wait until zero in-flight pushes from dispatcher */
	while (sub->in_flight > 0)
		g_cond_wait(&sub->drain_cond, &hub->sub_mutex);
	g_mutex_unlock(&hub->sub_mutex);

	if (was_active) {
		hub_update_track_counts(
			hub,
			wants_video ? -1 : 0,
			(amode == HUB_SUB_AUDIO_OPUS) ? -1 : 0,
			(amode == HUB_SUB_AUDIO_AAC) ? -1 : 0);
	}

	/* Remove src-pad probe safely */
	g_mutex_lock(&sub->lock);
	gulong pid = sub->video_probe_id;
	sub->video_probe_id = 0;
	hub_recov_bump_branch_gen(&sub->recov);
	GstElement *vsrc = sub->video_appsrc;
	sub->video_appsrc = NULL;
	GstElement *asrc = sub->audio_appsrc;
	sub->audio_appsrc = NULL;
	g_mutex_unlock(&sub->lock);

	if (vsrc) {
		if (pid) {
			GstPad *src_pad = gst_element_get_static_pad(vsrc, "src");
			if (src_pad) {
				gst_pad_remove_probe(src_pad, pid);
				gst_object_unref(src_pad);
			}
		}
		gst_object_unref(vsrc);
	}
	if (asrc)
		gst_object_unref(asrc);

	if (removed)
		gst_hub_subscriber_unref(sub); /* drop list ref */
	gst_hub_subscriber_unref(sub);     /* drop caller ref */
}

/* Metadata validity policy (§3.2.F): copy allowlisted offset-independent metas to composed recovery buffer */
static void copy_allowlisted_metas_for_recovery(GstBuffer *src, GstBuffer *dst)
{
	if (!src || !dst) return;
	gpointer state = NULL;
	GstMeta *meta;
	GType ref_ts_api = gst_reference_timestamp_meta_api_get_type();
	while ((meta = gst_buffer_iterate_meta(src, &state)) != NULL) {
		if (meta->info && meta->info->api == ref_ts_api) {
			GstReferenceTimestampMeta *rtm = (GstReferenceTimestampMeta *)meta;
			gst_buffer_add_reference_timestamp_meta(dst, rtm->reference, rtm->timestamp, rtm->duration);
		}
	}
}

static bool buffer_has_no_share_memory(GstBuffer *buf)
{
	guint n = gst_buffer_n_memory(buf);
	for (guint i = 0; i < n; i++) {
		GstMemory *mem = gst_buffer_peek_memory(buf, i);
		if (mem && GST_MEMORY_FLAG_IS_SET(mem, GST_MEMORY_FLAG_NO_SHARE))
			return true;
	}
	return false;
}

static GstBuffer *copy_passthrough_buffer(gst_master_pipeline_t *hub, GstBuffer *orig)
{
	if (!orig) return NULL;
	if (buffer_has_no_share_memory(orig)) {
		hub->deep_copy_fallback_count++;
		return gst_buffer_copy_deep(orig);
	}
	return gst_buffer_copy_region(
		orig,
		GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS | GST_BUFFER_COPY_MEMORY | GST_BUFFER_COPY_META,
		0, -1);
}

typedef struct {
	gst_hub_subscriber_t *sub;
	char                 *msg;
	bool                  fatal;
} hub_sub_err_closure_t;

static gboolean invoke_sub_error_idle(gpointer data)
{
	hub_sub_err_closure_t *c = (hub_sub_err_closure_t *)data;
	if (c && c->sub && c->sub->error_cb)
		c->sub->error_cb(c->sub, c->msg ? c->msg : "push error", c->fatal, c->sub->error_user_data);
	return G_SOURCE_REMOVE;
}

static void free_sub_err_closure(gpointer data)
{
	hub_sub_err_closure_t *c = (hub_sub_err_closure_t *)data;
	if (!c) return;
	if (c->sub) gst_hub_subscriber_unref(c->sub);
	g_free(c->msg);
	g_free(c);
}

static void hub_quarantine_subscriber(gst_master_pipeline_t *hub, gst_hub_subscriber_t *sub,
                                      const char *reason, bool fatal_not_linked)
{
	bool dec_active = false;
	bool wants_video = false;
	hub_sub_audio_mode_t amode = HUB_SUB_AUDIO_NONE;
	g_mutex_lock(&hub->sub_mutex);
	if (!sub->quarantined) {
		sub->quarantined = true;
		if (sub->active) {
			sub->active = false;
			dec_active = true;
			wants_video = sub->wants_video;
			amode = sub->audio_mode;
		}
	}
	g_mutex_unlock(&hub->sub_mutex);

	if (dec_active) {
		hub_update_track_counts(
			hub,
			wants_video ? -1 : 0,
			(amode == HUB_SUB_AUDIO_OPUS) ? -1 : 0,
			(amode == HUB_SUB_AUDIO_AAC) ? -1 : 0);
	}

	blog(LOG_WARNING, "[obs-gstreamer-master] Quarantined subscriber '%s': %s",
		sub->name ? sub->name : "sub", reason ? reason : "error");

	if (hub->hub_main_ctx && sub->error_cb) {
		hub_sub_err_closure_t *c = g_new0(hub_sub_err_closure_t, 1);
		c->sub = gst_hub_subscriber_ref(sub);
		c->msg = g_strdup(reason ? reason : "push error");
		c->fatal = fatal_not_linked;
		g_main_context_invoke_full(hub->hub_main_ctx, G_PRIORITY_DEFAULT,
			invoke_sub_error_idle, c, free_sub_err_closure);
	}
}

static void dispatch_video_sample(gst_master_pipeline_t *hub, GstSample *sample, bool had_drop)
{
	GstBuffer *orig = gst_sample_get_buffer(sample);
	GstCaps *caps = gst_sample_get_caps(sample);
	if (!orig) return;

	uint64_t now = hub_now_ns();
	GstClockTime pts = GST_BUFFER_PTS(orig);
	GstClockTime dts = GST_BUFFER_DTS(orig);
	GstClockTime dur = GST_BUFFER_DURATION(orig);
	bool is_delta = GST_BUFFER_FLAG_IS_SET(orig, GST_BUFFER_FLAG_DELTA_UNIT);
	bool is_discont = GST_BUFFER_FLAG_IS_SET(orig, GST_BUFFER_FLAG_DISCONT);

	/* CFR-only PTS gap check */
	bool pts_gap = false;
	g_mutex_lock(&hub->pts_mutex);
	if (!hub->is_vfr && hub->has_last_video_out_pts && GST_CLOCK_TIME_IS_VALID(pts) &&
	    hub->cached_frame_duration > 0 && pts > hub->last_video_out_pts &&
	    (pts - hub->last_video_out_pts) > (2 * hub->cached_frame_duration)) {
		pts_gap = true;
	}
	if (GST_CLOCK_TIME_IS_VALID(pts)) {
		hub->last_video_out_pts = pts;
		hub->has_last_video_out_pts = true;
	}
	g_mutex_unlock(&hub->pts_mutex);

	if (had_drop || is_discont || pts_gap) {
		if (g_atomic_int_compare_and_exchange(&hub->master_waiting_for_idr, 0, 1))
			hub->idr_wait_start_ns = now;
		gst_master_pipeline_request_keyframe(hub);
	}

	/* Run canonical Annex-B scanner & recovery-AU builder */
	uint8_t *recov_bytes = NULL;
	size_t recov_size = 0;
	hub_au_result_t au_res = HUB_AU_FORWARD_DELTA;
	GstMapInfo map;
	if (gst_buffer_map(orig, &map, GST_MAP_READ)) {
		size_t cap = map.size + (HUB_PS_MAX_BYTES * 3) + 64;
		recov_bytes = g_malloc(cap);
		const char *reject_reason = NULL;
		hub_video_codec_t codec = hub->is_h265 ? HUB_CODEC_H265 : HUB_CODEC_H264;
		au_res = hub_build_canonical_recovery_au(
			&hub->ps_cache, codec, map.data, map.size, is_delta,
			recov_bytes, cap, &recov_size, &reject_reason);
		gst_buffer_unmap(orig, &map);
		if (au_res == HUB_AU_REJECTED) {
			blog(LOG_WARNING, "[obs-gstreamer-master] Rejected candidate recovery AU: %s",
				reject_reason ? reject_reason : "unknown");
		}
	}

	if (g_atomic_int_get(&hub->master_waiting_for_idr)) {
		if (au_res != HUB_AU_RECOVERY_OK) {
			g_free(recov_bytes);
			return;
		}
		g_atomic_int_set(&hub->master_waiting_for_idr, 0);
		hub->idr_recovery_count++;
		if (hub->idr_wait_start_ns > 0 && now > hub->idr_wait_start_ns)
			hub->total_idr_wait_ms += (now - hub->idr_wait_start_ns) / 1000000ULL;
		hub->idr_wait_start_ns = 0;
	}

	/* Snapshot active video subscribers */
	GPtrArray *subs = g_ptr_array_new();
	g_mutex_lock(&hub->sub_mutex);
	if (hub->subscribers) {
		for (guint i = 0; i < hub->subscribers->len; i++) {
			gst_hub_subscriber_t *s = g_ptr_array_index(hub->subscribers, i);
			if (s && s->active && !s->detaching && !s->quarantined && s->wants_video) {
				s->in_flight++;
				g_ptr_array_add(subs, gst_hub_subscriber_ref(s));
			}
		}
	}
	g_mutex_unlock(&hub->sub_mutex);

	for (guint i = 0; i < subs->len; i++) {
		gst_hub_subscriber_t *sub = g_ptr_array_index(subs, i);

		g_mutex_lock(&sub->lock);
		GstElement *vsrc = sub->video_appsrc ? gst_object_ref(sub->video_appsrc) : NULL;
		hub_recov_state_t rstate = sub->recov.state;
		/* Check 1s watchdog on pending accepted recovery IDR */
		if (hub_recov_check_watchdog(&sub->recov, now, HUB_RECOV_WATCHDOG_NS)) {
			rstate = HUB_RECOV_WAIT_IDR;
			gst_master_pipeline_request_keyframe(hub);
		}
		uint64_t bgen = sub->recov.branch_gen;
		hub_pts_mode_t pmode = sub->pts_mode;
		bool has_base = sub->has_video_base;
		uint64_t base_pts = sub->video_base_pts;
		g_mutex_unlock(&sub->lock);

		if (!vsrc)
			goto finish_sub;

		/* Dependent P-frames never forwarded while not STREAMING */
		bool sending_recovery = false;
		if (rstate != HUB_RECOV_STREAMING) {
			if (au_res != HUB_AU_RECOVERY_OK) {
				gst_object_unref(vsrc);
				goto finish_sub;
			}
			sending_recovery = true;
		} else if (had_drop) {
			g_mutex_lock(&sub->lock);
			hub_recov_invalidate(&sub->recov);
			g_mutex_unlock(&sub->lock);
			if (au_res != HUB_AU_RECOVERY_OK) {
				gst_object_unref(vsrc);
				goto finish_sub;
			}
			sending_recovery = true;
		}

		/* Advisory early-skip level pre-check */
		if (!sending_recovery && gst_app_src_get_current_level_buffers(GST_APP_SRC(vsrc)) >= 4) {
			g_mutex_lock(&sub->lock);
			sub->drop_count++;
			hub_recov_invalidate(&sub->recov);
			g_mutex_unlock(&sub->lock);
			gst_master_pipeline_request_keyframe(hub);
			gst_object_unref(vsrc);
			goto finish_sub;
		}

		GstBuffer *out = NULL;
		uint64_t tok = 0;
		if (sending_recovery) {
			out = gst_buffer_new_allocate(NULL, recov_size, NULL);
			if (out) {
				gst_buffer_fill(out, 0, recov_bytes, recov_size);
				GST_BUFFER_PTS(out) = pts;
				GST_BUFFER_DTS(out) = dts;
				GST_BUFFER_DURATION(out) = dur;
				GST_BUFFER_FLAGS(out) = GST_BUFFER_FLAGS(orig) | GST_BUFFER_FLAG_DISCONT;
				GST_BUFFER_OFFSET(out) = GST_BUFFER_OFFSET_NONE;
				GST_BUFFER_OFFSET_END(out) = GST_BUFFER_OFFSET_NONE;
				copy_allowlisted_metas_for_recovery(orig, out);
				g_mutex_lock(&sub->lock);
				tok = hub_recov_begin_attempt(&sub->recov, now);
				bgen = sub->recov.branch_gen;
				g_mutex_unlock(&sub->lock);
				gst_buffer_add_hub_recovery_meta(out, bgen, tok);
			}
		} else {
			out = copy_passthrough_buffer(hub, orig);
		}

		if (!out) {
			gst_object_unref(vsrc);
			goto finish_sub;
		}

		if (pmode == HUB_PTS_REBASE_ZERO && GST_CLOCK_TIME_IS_VALID(pts)) {
			if (!has_base) {
				base_pts = pts;
				g_mutex_lock(&sub->lock);
				sub->has_video_base = true;
				sub->video_base_pts = base_pts;
				g_mutex_unlock(&sub->lock);
			}
			GST_BUFFER_PTS(out) = (pts >= base_pts) ? (pts - base_pts) : 0;
			if (GST_CLOCK_TIME_IS_VALID(dts))
				GST_BUFFER_DTS(out) = (dts >= base_pts) ? (dts - base_pts) : 0;
		}

		if (caps)
			gst_app_src_set_caps(GST_APP_SRC(vsrc), caps);

		uint64_t push_t0 = hub_now_ns();
		GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(vsrc), out);
		uint64_t push_dur = hub_now_ns() - push_t0;
		gst_object_unref(vsrc);

		bool quarantine = false;
		g_mutex_lock(&sub->lock);
		hub_latency_stats_record(&sub->push_latency, push_dur);
		sub->push_count++;
		if (sending_recovery) {
			hub_recov_on_push_result(&sub->recov, bgen, tok, flow == GST_FLOW_OK);
		}
		if (flow == GST_FLOW_OK) {
			quarantine = hub_push_budget_record(&sub->push_budget, push_dur, now);
		}
		g_mutex_unlock(&sub->lock);

		/* Flow-return table (§3.2.G) */
		if (flow == GST_FLOW_FLUSHING || flow == GST_FLOW_EOS) {
			bool dec_active = false;
			bool wants_video = false;
			hub_sub_audio_mode_t amode = HUB_SUB_AUDIO_NONE;
			g_mutex_lock(&sub->lock);
			hub_recov_invalidate(&sub->recov);
			g_mutex_unlock(&sub->lock);
			g_mutex_lock(&hub->sub_mutex);
			if (sub->active) {
				sub->active = false;
				dec_active = true;
				wants_video = sub->wants_video;
				amode = sub->audio_mode;
			}
			g_mutex_unlock(&hub->sub_mutex);
			if (dec_active) {
				hub_update_track_counts(
					hub,
					wants_video ? -1 : 0,
					(amode == HUB_SUB_AUDIO_OPUS) ? -1 : 0,
					(amode == HUB_SUB_AUDIO_AAC) ? -1 : 0);
			}
		} else if (flow == GST_FLOW_NOT_LINKED) {
			hub_quarantine_subscriber(hub, sub, "GST_FLOW_NOT_LINKED", true);
		} else if (flow < 0) {
			hub_quarantine_subscriber(hub, sub, gst_flow_get_name(flow), false);
		} else if (quarantine) {
			hub_quarantine_subscriber(hub, sub, "push budget exceeded (>500us)", false);
		}

finish_sub:
		g_mutex_lock(&hub->sub_mutex);
		if (sub->in_flight > 0)
			sub->in_flight--;
		if (sub->in_flight == 0)
			g_cond_broadcast(&sub->drain_cond);
		g_mutex_unlock(&hub->sub_mutex);
		gst_hub_subscriber_unref(sub);
	}

	g_ptr_array_free(subs, TRUE);
	g_free(recov_bytes);
}

static void dispatch_audio_sample(gst_master_pipeline_t *hub, hub_track_t track, GstSample *sample, bool had_drop)
{
	GstBuffer *orig = gst_sample_get_buffer(sample);
	GstCaps *caps = gst_sample_get_caps(sample);
	if (!orig) return;

	hub_sub_audio_mode_t want = (track == HUB_TRACK_OPUS) ? HUB_SUB_AUDIO_OPUS : HUB_SUB_AUDIO_AAC;
	GstClockTime pts = GST_BUFFER_PTS(orig);
	GstClockTime dur = GST_BUFFER_DURATION(orig);

	GPtrArray *subs = g_ptr_array_new();
	g_mutex_lock(&hub->sub_mutex);
	if (hub->subscribers) {
		for (guint i = 0; i < hub->subscribers->len; i++) {
			gst_hub_subscriber_t *s = g_ptr_array_index(hub->subscribers, i);
			if (s && s->active && !s->detaching && !s->quarantined && s->audio_mode == want) {
				s->in_flight++;
				g_ptr_array_add(subs, gst_hub_subscriber_ref(s));
			}
		}
	}
	g_mutex_unlock(&hub->sub_mutex);

	for (guint i = 0; i < subs->len; i++) {
		gst_hub_subscriber_t *sub = g_ptr_array_index(subs, i);
		g_mutex_lock(&sub->lock);
		GstElement *asrc = sub->audio_appsrc ? gst_object_ref(sub->audio_appsrc) : NULL;
		hub_pts_mode_t pmode = sub->pts_mode;
		bool has_vbase = sub->has_video_base;
		uint64_t vbase = sub->video_base_pts;
		g_mutex_unlock(&sub->lock);

		if (!asrc) goto finish_asub;

		/* Encoded branch audio anchor: drop ending <= base_pts or overlapping */
		if (pmode == HUB_PTS_REBASE_ZERO && has_vbase && GST_CLOCK_TIME_IS_VALID(pts)) {
			uint64_t end_pts = GST_CLOCK_TIME_IS_VALID(dur) ? (pts + dur) : pts;
			if (end_pts <= vbase || pts < vbase) {
				gst_object_unref(asrc);
				goto finish_asub;
			}
		}

		GstBuffer *out = copy_passthrough_buffer(hub, orig);
		if (!out) {
			gst_object_unref(asrc);
			goto finish_asub;
		}
		if (had_drop)
			GST_BUFFER_FLAG_SET(out, GST_BUFFER_FLAG_DISCONT);

		if (pmode == HUB_PTS_REBASE_ZERO && has_vbase && GST_CLOCK_TIME_IS_VALID(pts)) {
			uint64_t rel = (pts >= vbase) ? (pts - vbase) : 0;
			GST_BUFFER_PTS(out) = rel;
			GST_BUFFER_DTS(out) = rel;
		}

		if (caps)
			gst_app_src_set_caps(GST_APP_SRC(asrc), caps);

		GstFlowReturn flow = gst_app_src_push_buffer(GST_APP_SRC(asrc), out);
		gst_object_unref(asrc);

		if (flow == GST_FLOW_NOT_LINKED)
			hub_quarantine_subscriber(hub, sub, "audio GST_FLOW_NOT_LINKED", true);
		else if (flow < 0 && flow != GST_FLOW_FLUSHING && flow != GST_FLOW_EOS)
			hub_quarantine_subscriber(hub, sub, gst_flow_get_name(flow), false);

finish_asub:
		g_mutex_lock(&hub->sub_mutex);
		if (sub->in_flight > 0)
			sub->in_flight--;
		if (sub->in_flight == 0)
			g_cond_broadcast(&sub->drain_cond);
		g_mutex_unlock(&hub->sub_mutex);
		gst_hub_subscriber_unref(sub);
	}
	g_ptr_array_free(subs, TRUE);
}

static gpointer hub_dispatcher_thread(gpointer data)
{
	gst_master_pipeline_t *hub = (gst_master_pipeline_t *)data;
	while (true) {
		g_mutex_lock(&hub->dispatch_mutex);
		while (!hub->dispatch_wake_pending && !hub->dispatch_stop && hub_spsc_queues_all_empty_locked(hub)) {
			g_cond_wait(&hub->dispatch_cond, &hub->dispatch_mutex);
		}
		if (hub->dispatch_stop) {
			g_mutex_unlock(&hub->dispatch_mutex);
			break;
		}
		hub->dispatch_wake_pending = false;
		g_mutex_unlock(&hub->dispatch_mutex);

		/* Bounded fair round-robin pass across Video, Opus, AAC */
		hub_track_t order[HUB_TRACK_COUNT];
		int quotas[HUB_TRACK_COUNT];
		hub_rr_sched_order(&hub->rr_sched, order, quotas);

		uint64_t pass_t0 = hub_now_ns();
		bool did_work = false;
		for (int i = 0; i < HUB_TRACK_COUNT; i++) {
			hub_track_t t = order[i];
			hub_spsc_queue_t *q = &hub->tracks[t].queue;
			if (!q->slots) continue;

			for (int k = 0; k < quotas[i]; k++) {
				size_t idx = 0;
				bool had_drop = false;
				GstSample *sample = NULL;
				uint64_t enq_ts = 0;

				g_mutex_lock(&q->lock);
				if (hub_ring_ctrl_pop(&q->ctrl, &idx, &had_drop)) {
					sample = q->slots[idx].sample;
					enq_ts = q->slots[idx].enqueue_ts_ns;
					q->slots[idx].sample = NULL;
				}
				g_mutex_unlock(&q->lock);

				if (!sample)
					break;
				did_work = true;

				uint64_t now = hub_now_ns();
				if (enq_ts > 0 && now >= enq_ts) {
					g_mutex_lock(&q->lock);
					hub_latency_stats_record(&q->residence_stats, now - enq_ts);
					g_mutex_unlock(&q->lock);
				}

				if (t == HUB_TRACK_VIDEO)
					dispatch_video_sample(hub, sample, had_drop);
				else
					dispatch_audio_sample(hub, t, sample, had_drop);

				gst_sample_unref(sample);
			}
		}

		if (did_work) {
			uint64_t pass_dur = hub_now_ns() - pass_t0;
			g_mutex_lock(&hub->dispatch_mutex);
			hub_latency_stats_record(&hub->dispatch_latency, pass_dur);
			g_mutex_unlock(&hub->dispatch_mutex);
		}
	}
	return NULL;
}

/* --- Telemetry Snapshot (v4.4 §3.7) --- */

void gst_master_pipeline_get_telemetry(gst_master_pipeline_t *hub, gst_master_telemetry_t *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!hub) return;

	g_snprintf(out->video_codec, sizeof(out->video_codec), "%s", hub->video_codec ? hub->video_codec : "h264");
	g_snprintf(out->video_encoder, sizeof(out->video_encoder), "%s", hub->selected_encoder ? hub->selected_encoder : "unknown");

	g_mutex_lock(&hub->state_mutex);
	out->active_video_subs = hub->tracks[HUB_TRACK_VIDEO].active_subs;
	out->active_opus_subs = hub->tracks[HUB_TRACK_OPUS].active_subs;
	out->active_aac_subs = hub->tracks[HUB_TRACK_AAC].active_subs;
	out->master_video_active = (out->active_video_subs > 0 && !hub->tracks[HUB_TRACK_VIDEO].ctrl.pipeline_failed);
	out->master_opus_active = (out->active_opus_subs > 0 && !hub->tracks[HUB_TRACK_OPUS].ctrl.pipeline_failed);
	out->master_aac_active = (out->active_aac_subs > 0 && !hub->tracks[HUB_TRACK_AAC].ctrl.pipeline_failed);
	g_snprintf(out->aac_encoder, sizeof(out->aac_encoder), "%s",
		hub->tracks[HUB_TRACK_AAC].selected_encoder ? hub->tracks[HUB_TRACK_AAC].selected_encoder : "");
	for (int t = 0; t < HUB_TRACK_COUNT; t++)
		out->appsink_dropped_delta[t] = hub->tracks[t].appsink_dropped_delta;
	g_mutex_unlock(&hub->state_mutex);

	for (int t = 0; t < HUB_TRACK_COUNT; t++) {
		hub_spsc_queue_t *q = &hub->tracks[t].queue;
		if (!q->slots) continue;
		g_mutex_lock(&q->lock);
		out->queue_depth[t] = q->ctrl.len;
		out->queue_peak[t] = q->ctrl.peak_len;
		out->queue_drops[t] = q->ctrl.drop_count;
		hub_latency_stats_snapshot(&q->residence_stats, &out->residence[t]);
		g_mutex_unlock(&q->lock);
	}

	g_mutex_lock(&hub->dispatch_mutex);
	hub_latency_stats_snapshot(&hub->enqueue_latency, &out->enqueue_latency);
	hub_latency_stats_snapshot(&hub->dispatch_latency, &out->dispatch_latency);
	g_mutex_unlock(&hub->dispatch_mutex);

	g_mutex_lock(&hub->pts_mutex);
	for (int a = 0; a < HUB_AUDIO_COUNT; a++) {
		out->master_audio_drop_count[a] = hub->audio_pts[a].drop_count;
		out->dropped_audio_duration_ns[a] = hub->audio_pts[a].dropped_duration_ns;
	}
	out->audio_domain_checked = hub->audio_domain_checked;
	out->audio_domain_offset_ns = (uint64_t)(hub->audio_domain_offset_ns >= 0
		? hub->audio_domain_offset_ns : -hub->audio_domain_offset_ns);
	g_mutex_unlock(&hub->pts_mutex);

	out->deep_copy_fallback_count = hub->deep_copy_fallback_count;
	out->idr_recovery_count = hub->idr_recovery_count;
	out->time_waiting_for_idr_ms = hub->total_idr_wait_ms;
	out->ps_validation_reject_count = hub->ps_cache.ps_validation_reject_count;

	g_mutex_lock(&hub->teardown_mutex);
	out->retained_bundles = hub->td_budget.retained_bundles;
	out->worker_slots_occupied = hub->td_budget.worker_slots_occupied;
	out->hung_worker_count = hub->td_budget.hung_worker_count;
	out->teardown_stuck_count = hub->td_budget.stuck_reaper_count;
	out->teardown_overflow_count = hub->td_budget.overflow_count;
	out->max_teardown_ms = hub->max_teardown_ms;
	g_mutex_unlock(&hub->teardown_mutex);
}

static void hub_start_v44_runtime(gst_master_pipeline_t *hub)
{
	hub_ps_cache_init(&hub->ps_cache, 1);
	hub_rr_sched_init(&hub->rr_sched);
	hub_latency_stats_init(&hub->enqueue_latency);
	hub_latency_stats_init(&hub->dispatch_latency);
	hub_td_budget_init(&hub->td_budget);

	hub->audio_pts[HUB_AUDIO_OPUS] = (hub_audio_pts_state_t){0};
	hub->audio_pts[HUB_AUDIO_AAC] = (hub_audio_pts_state_t){0};

	for (int t = 0; t < HUB_TRACK_COUNT; t++) {
		hub->tracks[t].track = (hub_track_t)t;
		hub_state_ctrl_init(&hub->tracks[t].ctrl);
		hub->tracks[t].pipe_gen = 1;
		hub->tracks[t].encoder_gen = 1;
		size_t cap = (t == HUB_TRACK_VIDEO) ? HUB_VIDEO_QUEUE_CAP
			: (t == HUB_TRACK_OPUS) ? HUB_OPUS_QUEUE_CAP : HUB_AAC_QUEUE_CAP;
		hub_spsc_queue_init(&hub->tracks[t].queue, cap);
	}

	g_cond_init(&hub->state_cond);
	g_mutex_init(&hub->dispatch_mutex);
	g_cond_init(&hub->dispatch_cond);
	g_mutex_init(&hub->sub_mutex);
	hub->subscribers = g_ptr_array_new();
	g_mutex_init(&hub->teardown_mutex);
	g_cond_init(&hub->teardown_cond);
	hub->teardown_queue = g_queue_new();
	hub->stuck_reaper_list = g_ptr_array_new();
	hub->shutdown_overflow_list = g_ptr_array_new();

	hub->hub_main_ctx = g_main_context_new();
	hub->hub_main_loop = g_main_loop_new(hub->hub_main_ctx, FALSE);
	hub->hub_main_thread = g_thread_new("hub-main-ctx", hub_main_loop_thread, hub);

	if (hub->pipe && hub->appsink) {
		attach_master_appsink_callbacks(hub, HUB_TRACK_VIDEO, hub->appsink);
		hub->tracks[HUB_TRACK_VIDEO].pipe = hub->pipe;
		hub->tracks[HUB_TRACK_VIDEO].appsrc = hub->appsrc;
		hub->tracks[HUB_TRACK_VIDEO].appsink = hub->appsink;
		attach_master_bus_watch(hub, HUB_TRACK_VIDEO, hub->pipe, hub->tracks[HUB_TRACK_VIDEO].pipe_gen);
	}

	hub->state_thread = g_thread_new("hub-state-worker", master_state_worker_thread, hub);
	hub->dispatch_thread = g_thread_new("hub-dispatcher", hub_dispatcher_thread, hub);
	for (int i = 0; i < HUB_MAX_TEARDOWN_WORKERS; i++) {
		char tname[32];
		g_snprintf(tname, sizeof(tname), "hub-teardown-%d", i);
		hub->teardown_workers[i] = g_thread_new(tname, hub_teardown_worker_thread, hub);
	}
}

gst_master_pipeline_t *gst_master_pipeline_create(const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool gpu_input, gst_master_state_cb state_cb, gpointer user_data)
{
	return gst_master_pipeline_create_with_format(custom_master_pipe, encoder_type, video_codec, bitrate_kbps, keyint_sec, width, height, fps_num, fps_den, gpu_input, GST_VIDEO_FORMAT_RGBA, state_cb, user_data);
}

gst_master_pipeline_t *gst_master_pipeline_create_with_format(const char *custom_master_pipe, const char *encoder_type, const char *video_codec, int bitrate_kbps, int keyint_sec, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool gpu_input, GstVideoFormat raw_format, gst_master_state_cb state_cb, gpointer user_data)
{
	gst_master_pipeline_t *hub = bzalloc(sizeof(gst_master_pipeline_t));
	g_atomic_int_set(&hub->refcount, 1);
	g_mutex_init(&hub->branch_mutex);
	g_mutex_init(&hub->state_mutex);
	g_mutex_init(&hub->pts_mutex);
	g_mutex_init(&hub->error_task_mutex);
	g_cond_init(&hub->error_task_cond);

	hub->clock = gst_system_clock_obtain();
	if (hub->clock)
		g_object_set(hub->clock, "clock-type", GST_CLOCK_TYPE_MONOTONIC, NULL);

	hub->width = width;
	hub->height = height;
	hub->fps_num = fps_num ? fps_num : 60;
	hub->fps_den = fps_den ? fps_den : 1;
	hub->cached_frame_duration = gst_util_uint64_scale_int(GST_SECOND, hub->fps_den, hub->fps_num);
	hub->gpu_buffer_slots = GST_MASTER_DEFAULT_GPU_SLOTS;
	hub->state_cb = state_cb;
	hub->state_user_data = user_data;
	hub->gpu_input = false;
	hub->requested_raw_format = (raw_format != GST_VIDEO_FORMAT_UNKNOWN) ? raw_format : GST_VIDEO_FORMAT_RGBA;
	hub->video_codec = bstrdup(video_codec ? video_codec : "h264");
	hub->is_h265 = (g_strcmp0(hub->video_codec, "h265") == 0);

	const char *chosen_enc = gst_master_pipeline_select_encoder(encoder_type, hub->video_codec, gpu_input);
	hub->selected_encoder = bstrdup(chosen_enc);

	bool is_hw_gpu_enc = false;
#if HAVE_GST_D3D11
	hub->is_d3d11_encoder = is_d3d11_memory_encoder(chosen_enc);
	if (hub->is_d3d11_encoder)
		is_hw_gpu_enc = true;
#endif
#if HAVE_GST_GL
	if (is_gl_memory_encoder(chosen_enc) &&
	    gst_master_pipeline_element_available("glcolorconvert"))
		is_hw_gpu_enc = true;
#endif

	bool custom_gpu_pipe = false;
	if (custom_master_pipe && custom_master_pipe[0])
	{
#if HAVE_GST_D3D11
		custom_gpu_pipe = strstr(custom_master_pipe, "memory:D3D11Memory") != NULL;
#endif
#if HAVE_GST_GL
		custom_gpu_pipe = custom_gpu_pipe ||
			(strstr(custom_master_pipe, "memory:GLMemory") != NULL &&
			 strstr(custom_master_pipe, "glcolorconvert") != NULL &&
			 strstr(custom_master_pipe, "format=RGBA") != NULL);
#endif
	}
	bool allow_gpu_pipe = (!custom_master_pipe || !custom_master_pipe[0])
		? is_hw_gpu_enc
		: custom_gpu_pipe;

	if (gpu_input && allow_gpu_pipe)
	{
#if HAVE_GST_D3D11
		if (init_obs_d3d11_device(hub))
		{
			hub->gpu_input = true;
		}
#endif
#if HAVE_GST_GL
		if (!hub->gpu_input && init_obs_gl_context(hub))
		{
			hub->gpu_input = true;
		}
#endif
		if (!hub->gpu_input)
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] GPU input context unavailable; falling back to CPU staging surface");
		}
	}

	hub->pipe = create_master_encoder_pipeline(hub, custom_master_pipe, encoder_type, bitrate_kbps, keyint_sec);
	if (hub->pipe)
	{
		hub->appsrc = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_appsrc");
		hub->appsink = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_appsink");
		hub->tee = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_tee");
	}
	if (custom_master_pipe && custom_master_pipe[0] &&
	    hub->appsrc && (hub->appsink || hub->tee) &&
	    !validate_custom_master_appsrc(hub))
	{
		gst_master_pipeline_destroy(hub);
		return NULL;
	}

	g_atomic_int_set(&hub->active_destinations, 0);
	GstStateChangeReturn state_ret = GST_STATE_CHANGE_FAILURE;
	if (hub->pipe && hub->appsrc && (hub->appsink || hub->tee))
	{
		state_ret = gst_element_set_state(hub->pipe, GST_STATE_PAUSED);
	}

	/* If initial encoder failed to parse or failed state change, try codec-matched fallback encoders */
	if ((!hub->pipe || !hub->appsrc || !(hub->appsink || hub->tee) || state_ret == GST_STATE_CHANGE_FAILURE) &&
	    (!custom_master_pipe || !custom_master_pipe[0]))
	{
		static const char *const fallback_h264_encoders[] = {
#if HAVE_GST_D3D11
			"nvd3d11h264enc",
			"mfh264enc",
#endif
#if HAVE_GST_GL
			"vah264enc",
			"vaapih264enc",
#endif
			"nvh264enc",
			"qsvh264enc",
			"amfh264enc",
			"x264enc",
			NULL
		};
		static const char *const fallback_h265_encoders[] = {
#if HAVE_GST_D3D11
			"nvd3d11h265enc",
			"mfh265enc",
#endif
#if HAVE_GST_GL
			"vah265enc",
#endif
			"nvh265enc",
			"qsvh265enc",
			"amfh265enc",
			"x265enc",
			NULL
		};
		bool is_h265 = hub->video_codec && g_strcmp0(hub->video_codec, "h265") == 0;
		const char *const *fallback_encoders = is_h265 ? fallback_h265_encoders : fallback_h264_encoders;

		for (int i = 0; fallback_encoders[i] != NULL; i++)
		{
			const char *candidate = fallback_encoders[i];
			if (hub->selected_encoder && g_strcmp0(candidate, hub->selected_encoder) == 0)
				continue;
			if (!gst_master_pipeline_element_available(candidate))
				continue;

			blog(LOG_WARNING, "[obs-gstreamer-master] Encoder '%s' failed state change; trying '%s' (gpu_input=%s)",
				hub->selected_encoder, candidate, hub->gpu_input ? "yes" : "no");

			if (hub->pipe) gst_element_set_state(hub->pipe, GST_STATE_NULL);
			if (hub->appsrc) gst_object_unref(hub->appsrc);
			if (hub->appsink) gst_object_unref(hub->appsink);
			if (hub->tee) gst_object_unref(hub->tee);
			hub->appsrc = NULL;
			hub->appsink = NULL;
			hub->tee = NULL;
			if (hub->pipe) gst_object_unref(hub->pipe);
			hub->pipe = NULL;

			bfree(hub->selected_encoder);
			hub->selected_encoder = bstrdup(candidate);
#if HAVE_GST_D3D11
			hub->is_d3d11_encoder = is_d3d11_memory_encoder(candidate);
#endif

			hub->pipe = create_master_encoder_pipeline(hub, custom_master_pipe, candidate, bitrate_kbps, keyint_sec);
			if (!hub->pipe) continue;

			hub->appsrc = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_appsrc");
			hub->appsink = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_appsink");
			hub->tee = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_tee");
			if (!hub->appsrc || !(hub->appsink || hub->tee)) continue;

			state_ret = gst_element_set_state(hub->pipe, GST_STATE_PAUSED);
			if (state_ret != GST_STATE_CHANGE_FAILURE)
			{
				bool cand_gpu_enc = false;
#if HAVE_GST_D3D11
				if (hub->is_d3d11_encoder)
					cand_gpu_enc = true;
#endif
#if HAVE_GST_GL
				if (hub->gl_rgb_pipeline)
					cand_gpu_enc = true;
#endif
				if (hub->gpu_input && !cand_gpu_enc)
				{
					hub->gpu_input = false;
#if HAVE_GST_D3D11
					destroy_d3d11_texture_slot(hub);
					if (hub->d3d11_device)
					{
						gst_object_unref(hub->d3d11_device);
						hub->d3d11_device = NULL;
					}
					if (hub->d3d11_native_device)
					{
						ID3D11Device_Release(hub->d3d11_native_device);
						hub->d3d11_native_device = NULL;
					}
#endif
#if HAVE_GST_GL
					destroy_gl_texture_slot(hub);
					if (hub->gl_context)
					{
						gst_object_unref(hub->gl_context);
						hub->gl_context = NULL;
					}
					if (hub->gl_app_context)
					{
						gst_object_unref(hub->gl_app_context);
						hub->gl_app_context = NULL;
					}
					if (hub->gl_display)
					{
						gst_object_unref(hub->gl_display);
						hub->gl_display = NULL;
					}
#endif
				}
				break;
			}
		}
	}

	if (state_ret == GST_STATE_CHANGE_FAILURE && hub->gpu_input)
	{
		blog(LOG_WARNING, "[obs-gstreamer-master] GPU input pipeline failed to initialize; retrying with CPU texture readback");
		if (hub->pipe) gst_element_set_state(hub->pipe, GST_STATE_NULL);
		if (hub->appsrc) gst_object_unref(hub->appsrc);
		if (hub->appsink) gst_object_unref(hub->appsink);
		if (hub->tee) gst_object_unref(hub->tee);
		hub->appsrc = NULL;
		hub->appsink = NULL;
		hub->tee = NULL;
		if (hub->pipe) gst_object_unref(hub->pipe);
		hub->pipe = NULL;
		hub->gpu_input = false;
#if HAVE_GST_D3D11
		destroy_d3d11_texture_slot(hub);
		if (hub->d3d11_device)
		{
			gst_object_unref(hub->d3d11_device);
			hub->d3d11_device = NULL;
		}
		if (hub->d3d11_native_device)
		{
			ID3D11Device_Release(hub->d3d11_native_device);
			hub->d3d11_native_device = NULL;
		}
		hub->d3d11_texture_ready = false;
#endif
#if HAVE_GST_GL
		destroy_gl_texture_slot(hub);
		if (hub->gl_context)
		{
			gst_object_unref(hub->gl_context);
			hub->gl_context = NULL;
		}
		if (hub->gl_app_context)
		{
			gst_object_unref(hub->gl_app_context);
			hub->gl_app_context = NULL;
		}
		if (hub->gl_display)
		{
			gst_object_unref(hub->gl_display);
			hub->gl_display = NULL;
		}
		hub->gl_texture_ready = false;
		hub->gl_rgb_pipeline = false;
#endif
		if (hub->selected_encoder)
		{
			bfree(hub->selected_encoder);
			hub->selected_encoder = NULL;
		}
		const char *cpu_enc = gst_master_pipeline_select_encoder(encoder_type, hub->video_codec, false);
		hub->selected_encoder = bstrdup(cpu_enc);
#if HAVE_GST_D3D11
		hub->is_d3d11_encoder = false;
#endif

		hub->pipe = create_master_encoder_pipeline(hub, custom_master_pipe, encoder_type, bitrate_kbps, keyint_sec);
		if (!hub->pipe)
		{
			gst_master_pipeline_destroy(hub);
			return NULL;
		}
		hub->appsrc = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_appsrc");
		hub->appsink = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_appsink");
		hub->tee = gst_bin_get_by_name(GST_BIN(hub->pipe), "hub_tee");
		if (!hub->appsrc || !(hub->appsink || hub->tee))
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Fallback pipeline missing hub_appsrc or hub_appsink");
			gst_master_pipeline_destroy(hub);
			return NULL;
		}
		state_ret = gst_element_set_state(hub->pipe, GST_STATE_PAUSED);
	}

	if (state_ret == GST_STATE_CHANGE_FAILURE)
	{
		GstBus *bus = (hub && hub->pipe) ? gst_element_get_bus(hub->pipe) : NULL;
		if (bus)
		{
			GstMessage *msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
			if (msg)
			{
				GError *err = NULL;
				gchar *debug_info = NULL;
				gst_message_parse_error(msg, &err, &debug_info);
				blog(LOG_ERROR, "[obs-gstreamer-master] Failed to initialize master pipeline from element '%s': %s (debug: %s)",
					GST_MESSAGE_SRC(msg) ? GST_ELEMENT_NAME(GST_MESSAGE_SRC(msg)) : "unknown",
					err ? err->message : "State change failure",
					debug_info ? debug_info : "none");
				if (err) g_error_free(err);
				g_free(debug_info);
				gst_message_unref(msg);
			}
			else
			{
				blog(LOG_ERROR, "[obs-gstreamer-master] Failed to initialize master pipeline (state change failure)");
			}
			gst_object_unref(bus);
		}
		else
		{
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to initialize master pipeline");
		}
		gst_master_pipeline_destroy(hub);
		return NULL;
	}

	if (!hub->gpu_input)
	{
		gst_video_info_init(&hub->raw_video_info);
		GstVideoFormat slot_fmt = (hub->appsrc_format != GST_VIDEO_FORMAT_UNKNOWN)
			? hub->appsrc_format
			: GST_VIDEO_FORMAT_RGBA;
		if (width == 0 || height == 0 ||
		    !gst_video_info_set_format(&hub->raw_video_info, slot_fmt, width, height) ||
		    GST_VIDEO_INFO_SIZE(&hub->raw_video_info) == 0) {
			blog(LOG_ERROR, "[obs-gstreamer-master] Invalid dimensions/format for reusable CPU frame slot (%ux%u, format=%s)",
				width, height, gst_video_format_to_string(slot_fmt));
			gst_master_pipeline_destroy(hub);
			return NULL;
		}

		gstreamer_cpu_frame_slot_t *slot = gstreamer_cpu_frame_slot_create(GST_VIDEO_INFO_SIZE(&hub->raw_video_info));
		if (!slot) {
			blog(LOG_ERROR, "[obs-gstreamer-master] Failed to allocate reusable CPU frame slot");
			gst_master_pipeline_destroy(hub);
			return NULL;
		}
		hub->cpu_frame_slot = slot;
		hub->cpu_frame_cache = g_new0(gstreamer_video_frame_cache_t, 1);
	}

	hub_start_v44_runtime(hub);
	if (state_cb) state_cb(false, user_data);

	return hub;
}

const char *gst_master_pipeline_get_codec(gst_master_pipeline_t *hub)
{
	return (hub && hub->video_codec) ? hub->video_codec : "h264";
}

GstElement *gst_master_pipeline_get_pipe(gst_master_pipeline_t *hub)
{
	return hub ? hub->pipe : NULL;
}

GstElement *gst_master_pipeline_get_tee(gst_master_pipeline_t *hub)
{
	return hub ? hub->tee : NULL;
}

GstClock *gst_master_pipeline_get_clock(gst_master_pipeline_t *hub)
{
	return hub ? hub->clock : NULL;
}

GstElement *gst_master_pipeline_ref_pipe(gst_master_pipeline_t *hub)
{
	if (!hub) return NULL;
	g_mutex_lock(&hub->branch_mutex);
	GstElement *pipe = (hub->pipe && !g_atomic_int_get(&hub->destroying)) ? gst_object_ref(hub->pipe) : NULL;
	g_mutex_unlock(&hub->branch_mutex);
	return pipe;
}

GstClock *gst_master_pipeline_ref_clock(gst_master_pipeline_t *hub)
{
	if (!hub) return NULL;
	g_mutex_lock(&hub->branch_mutex);
	GstClock *clock = (hub->clock && !g_atomic_int_get(&hub->destroying)) ? gst_object_ref(hub->clock) : NULL;
	g_mutex_unlock(&hub->branch_mutex);
	return clock;
}

gst_master_pipeline_t *gst_master_pipeline_ref(gst_master_pipeline_t *hub)
{
	if (!hub) return NULL;
	g_atomic_int_inc(&hub->refcount);
	return hub;
}

void gst_master_pipeline_unref(gst_master_pipeline_t *hub)
{
	if (!hub || !g_atomic_int_dec_and_test(&hub->refcount))
		return;

	if (hub->branches)
	{
		g_ptr_array_free(hub->branches, TRUE);
		hub->branches = NULL;
	}
	if (hub->subscribers)
	{
		g_ptr_array_free(hub->subscribers, TRUE);
		hub->subscribers = NULL;
	}
	if (hub->teardown_queue)
	{
		g_queue_free(hub->teardown_queue);
		hub->teardown_queue = NULL;
	}
	if (hub->stuck_reaper_list)
	{
		g_ptr_array_free(hub->stuck_reaper_list, TRUE);
		hub->stuck_reaper_list = NULL;
	}
	if (hub->shutdown_overflow_list)
	{
		g_ptr_array_free(hub->shutdown_overflow_list, TRUE);
		hub->shutdown_overflow_list = NULL;
	}
	if (hub->hub_main_loop)
	{
		g_main_loop_unref(hub->hub_main_loop);
		hub->hub_main_loop = NULL;
	}
	if (hub->hub_main_ctx)
	{
		g_main_context_unref(hub->hub_main_ctx);
		hub->hub_main_ctx = NULL;
	}

	g_cond_clear(&hub->teardown_cond);
	g_mutex_clear(&hub->teardown_mutex);
	g_mutex_clear(&hub->sub_mutex);
	g_cond_clear(&hub->dispatch_cond);
	g_mutex_clear(&hub->dispatch_mutex);
	g_cond_clear(&hub->state_cond);
	g_cond_clear(&hub->error_task_cond);
	g_mutex_clear(&hub->error_task_mutex);
	g_mutex_clear(&hub->branch_mutex);
	g_mutex_clear(&hub->state_mutex);
	g_mutex_clear(&hub->pts_mutex);
	bfree(hub);
}

void gst_master_pipeline_destroy(gst_master_pipeline_t *hub)
{
	if (!hub) return;

	g_atomic_int_set(&hub->destroying, 1);
	hub_disconnect_obs_audio(hub);

	/* Detach any remaining v4.4 subscribers */
	while (hub->subscribers)
	{
		g_mutex_lock(&hub->sub_mutex);
		gst_hub_subscriber_t *sub = (hub->subscribers->len > 0)
			? gst_hub_subscriber_ref(g_ptr_array_index(hub->subscribers, 0))
			: NULL;
		g_mutex_unlock(&hub->sub_mutex);
		if (!sub)
			break;
		gst_master_pipeline_detach_subscriber(hub, sub);
	}

	/* Detach any remaining legacy output branches before tearing down hub->pipe */
	while (true)
	{
		g_mutex_lock(&hub->branch_mutex);
		gst_master_branch_t *branch = (hub->branches && hub->branches->len > 0)
			? gst_master_branch_ref(g_ptr_array_index(hub->branches, 0))
			: NULL;
		g_mutex_unlock(&hub->branch_mutex);
		if (!branch)
			break;
		detach_branch_internal(hub, branch, false);
		gst_master_branch_unref(branch);
	}

	/* Stop dispatcher thread */
	if (hub->dispatch_thread)
	{
		g_mutex_lock(&hub->dispatch_mutex);
		hub->dispatch_stop = true;
		g_cond_broadcast(&hub->dispatch_cond);
		g_mutex_unlock(&hub->dispatch_mutex);
		g_thread_join(hub->dispatch_thread);
		hub->dispatch_thread = NULL;
	}

	/* Stop single-owner state worker */
	if (hub->state_thread)
	{
		g_mutex_lock(&hub->state_mutex);
		hub->state_stop = true;
		g_cond_broadcast(&hub->state_cond);
		g_mutex_unlock(&hub->state_mutex);
		g_thread_join(hub->state_thread);
		hub->state_thread = NULL;
	}

	/* Bounded 3s shutdown wait for teardown worker pool (Table §3.3 Cases 1-5) */
	g_mutex_lock(&hub->teardown_mutex);
	hub->teardown_stop = true;
	g_cond_broadcast(&hub->teardown_cond);
	gint64 td_deadline = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
	while (hub->td_budget.retained_bundles > hub->td_budget.hung_worker_count + (int)hub->td_budget.stuck_reaper_count &&
	       g_get_monotonic_time() < td_deadline)
	{
		g_cond_wait_until(&hub->teardown_cond, &hub->teardown_mutex, td_deadline);
	}
	int remaining_retained = hub->td_budget.retained_bundles;
	int remaining_hung = hub->td_budget.hung_worker_count;
	g_mutex_unlock(&hub->teardown_mutex);

	if (remaining_retained > 0)
	{
		blog(LOG_ERROR, "[obs-gstreamer-master] Shutdown wait expired with retained_bundles=%d hung=%d stuck=%" G_GUINT64_FORMAT "; retaining hub until process exit (never force-unrefing live/blocked objects)",
			remaining_retained, remaining_hung, hub->td_budget.stuck_reaper_count);
		/* Pin ref so waking hung workers never touch freed hub memory */
		gst_master_pipeline_ref(hub);
	}
	else
	{
		for (int i = 0; i < HUB_MAX_TEARDOWN_WORKERS; i++)
		{
			if (hub->teardown_workers[i])
			{
				g_thread_join(hub->teardown_workers[i]);
				hub->teardown_workers[i] = NULL;
			}
		}
	}

	/* Clear borrowed video pointers before tearing down hub->pipe */
	hub->tracks[HUB_TRACK_VIDEO].pipe = NULL;
	hub->tracks[HUB_TRACK_VIDEO].appsrc = NULL;
	hub->tracks[HUB_TRACK_VIDEO].appsink = NULL;

	/* Remove bus watches and quit hub main context loop */
	for (int t = 0; t < HUB_TRACK_COUNT; t++)
	{
		if (hub->tracks[t].bus_source)
		{
			g_source_destroy(hub->tracks[t].bus_source);
			g_source_unref(hub->tracks[t].bus_source);
			hub->tracks[t].bus_source = NULL;
		}
		hub_spsc_queue_clear_and_free(&hub->tracks[t].queue);
		g_free(hub->tracks[t].selected_encoder);
		hub->tracks[t].selected_encoder = NULL;
	}

	if (hub->hub_main_loop)
		g_main_loop_quit(hub->hub_main_loop);
	if (hub->hub_main_thread)
	{
		g_thread_join(hub->hub_main_thread);
		hub->hub_main_thread = NULL;
	}

	/* Tear down on-demand audio master pipelines */
	for (int t = HUB_TRACK_OPUS; t <= HUB_TRACK_AAC; t++)
	{
		GstElement *ap = hub->tracks[t].pipe;
		hub->tracks[t].pipe = NULL;
		if (hub->tracks[t].appsink) {
			gst_app_sink_set_callbacks(GST_APP_SINK(hub->tracks[t].appsink), &(GstAppSinkCallbacks){0}, NULL, NULL);
			gst_object_unref(hub->tracks[t].appsink);
			hub->tracks[t].appsink = NULL;
		}
		if (hub->tracks[t].appsrc) {
			gst_object_unref(hub->tracks[t].appsrc);
			hub->tracks[t].appsrc = NULL;
		}
		if (ap) {
			gst_element_set_state(ap, GST_STATE_NULL);
			gst_object_unref(ap);
		}
	}

	/* Wait for any in-flight async branch error handlers before destroying hub->pipe */
	g_mutex_lock(&hub->error_task_mutex);
	while (hub->pending_error_tasks > 0)
		g_cond_wait(&hub->error_task_cond, &hub->error_task_mutex);
	g_mutex_unlock(&hub->error_task_mutex);

	g_mutex_lock(&hub->branch_mutex);
	GstElement *pipe_to_free = hub->pipe;
	hub->pipe = NULL;
	GstElement *appsrc_to_free = hub->appsrc;
	hub->appsrc = NULL;
	GstElement *appsink_to_free = hub->appsink;
	hub->appsink = NULL;
	GstElement *tee_to_free = hub->tee;
	hub->tee = NULL;
	GstClock *clock_to_free = hub->clock;
	hub->clock = NULL;
	g_mutex_unlock(&hub->branch_mutex);
	if (appsink_to_free) {
		gst_app_sink_set_callbacks(GST_APP_SINK(appsink_to_free), &(GstAppSinkCallbacks){0}, NULL, NULL);
		gst_object_unref(appsink_to_free);
	}

	if (pipe_to_free)
	{
		GstBus *bus = gst_element_get_bus(pipe_to_free);
		if (bus)
		{
			gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
			gst_bus_set_flushing(bus, TRUE);
			gst_object_unref(bus);
		}

		GstStateChangeReturn state_ret = gst_element_set_state(pipe_to_free, GST_STATE_NULL);
		GstState cur_state = GST_STATE_VOID_PENDING, pend_state = GST_STATE_VOID_PENDING;
		if (state_ret == GST_STATE_CHANGE_ASYNC)
			state_ret = gst_element_get_state(pipe_to_free, &cur_state, &pend_state, 500 * GST_MSECOND);
		else
			gst_element_get_state(pipe_to_free, &cur_state, &pend_state, 0);

		if (cur_state != GST_STATE_NULL)
		{
			blog(LOG_WARNING, "[obs-gstreamer-master] Pipeline %p stayed in %s/%s (ret=%s) after set_state(NULL); forcing children to NULL",
				(void *)pipe_to_free,
				gst_element_state_get_name(cur_state),
				gst_element_state_get_name(pend_state),
				gst_element_state_change_return_get_name(state_ret));

			if (GST_IS_BIN(pipe_to_free))
			{
				GPtrArray *children = g_ptr_array_new_with_free_func(gst_object_unref);
				GstIterator *it = gst_bin_iterate_elements(GST_BIN(pipe_to_free));
				if (it)
				{
					GValue item = G_VALUE_INIT;
					while (gst_iterator_next(it, &item) == GST_ITERATOR_OK)
					{
						GstElement *child = GST_ELEMENT(g_value_get_object(&item));
						if (child)
							g_ptr_array_add(children, gst_object_ref(child));
						g_value_reset(&item);
					}
					g_value_unset(&item);
					gst_iterator_free(it);
				}

				for (guint i = 0; i < children->len; i++)
				{
					GstElement *child = GST_ELEMENT(g_ptr_array_index(children, i));
					if (gst_element_is_locked_state(child))
						gst_element_set_locked_state(child, FALSE);
					GstState c_cur = GST_STATE_VOID_PENDING, c_pend = GST_STATE_VOID_PENDING;
					gst_element_get_state(child, &c_cur, &c_pend, 0);
					if (c_cur != GST_STATE_NULL || c_pend != GST_STATE_VOID_PENDING)
					{
						GstStateChangeReturn cret = gst_element_set_state(child, GST_STATE_NULL);
						if (cret == GST_STATE_CHANGE_ASYNC)
							gst_element_get_state(child, &c_cur, &c_pend, 250 * GST_MSECOND);
						else
							gst_element_get_state(child, &c_cur, &c_pend, 0);
						if (c_cur != GST_STATE_NULL)
						{
							blog(LOG_WARNING, "[obs-gstreamer-master] Stubborn child '%s' in state %s/%s during destroy; removing from pipeline",
								GST_ELEMENT_NAME(child),
								gst_element_state_get_name(c_cur),
								gst_element_state_get_name(c_pend));
							gst_bin_remove(GST_BIN(pipe_to_free), child);
						}
					}
				}
				g_ptr_array_unref(children);
			}

			state_ret = gst_element_set_state(pipe_to_free, GST_STATE_NULL);
			if (state_ret == GST_STATE_CHANGE_ASYNC)
				gst_element_get_state(pipe_to_free, &cur_state, &pend_state, 250 * GST_MSECOND);
			else
				gst_element_get_state(pipe_to_free, &cur_state, &pend_state, 0);
		}

		if (appsrc_to_free)
			gst_object_unref(appsrc_to_free);
		if (tee_to_free)
			gst_object_unref(tee_to_free);
		gst_object_unref(pipe_to_free);
	}
	else
	{
		if (appsrc_to_free)
			gst_object_unref(appsrc_to_free);
		if (tee_to_free)
			gst_object_unref(tee_to_free);
	}

	if (clock_to_free)
		gst_object_unref(clock_to_free);

	if (hub->stagesurf)
	{
		obs_enter_graphics();
		gs_stagesurface_destroy(hub->stagesurf);
		hub->stagesurf = NULL;
		obs_leave_graphics();
	}

#if HAVE_GST_D3D11
	destroy_d3d11_texture_slot(hub);
	if (hub->d3d11_device)
	{
		gst_object_unref(hub->d3d11_device);
		hub->d3d11_device = NULL;
	}
	if (hub->d3d11_native_device)
	{
		ID3D11Device_Release(hub->d3d11_native_device);
		hub->d3d11_native_device = NULL;
	}
#endif

#if HAVE_GST_GL
	destroy_gl_texture_slot(hub);
	if (hub->gl_context)
	{
		gst_object_unref(hub->gl_context);
		hub->gl_context = NULL;
	}
	if (hub->gl_app_context)
	{
		gst_object_unref(hub->gl_app_context);
		hub->gl_app_context = NULL;
	}
	if (hub->gl_display)
	{
		gst_object_unref(hub->gl_display);
		hub->gl_display = NULL;
	}
#endif

	if (hub->selected_encoder)
	{
		bfree(hub->selected_encoder);
		hub->selected_encoder = NULL;
	}

	if (hub->video_codec)
	{
		bfree(hub->video_codec);
		hub->video_codec = NULL;
	}
	g_free(hub->colorimetry_str);
	hub->colorimetry_str = NULL;
	gstreamer_cpu_frame_slot_unref((gstreamer_cpu_frame_slot_t *)hub->cpu_frame_slot);
	hub->cpu_frame_slot = NULL;
	g_free(hub->cpu_frame_cache);
	hub->cpu_frame_cache = NULL;

	gst_master_pipeline_unref(hub);
}
