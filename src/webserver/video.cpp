// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "video.h"
#include "guest_memory.h"
#include "webserver.h"

#include "webserver/private/frame_tap.h"

#include "gui/render/render_shared.h"
#include "misc/rendered_image.h"
#include "misc/unicode.h"
#include "misc/video.h"

#include "hardware/memory.h"
#include "ints/int10.h"
#include "lua/lua_api.h"
#include "utils/fnv_hash.h"
#include "utils/string_utils.h"

#include "libs/json/json.h"

#include <jpeglib.h>
#include <png.h>

#include <algorithm>
#include <csetjmp>
#include <cstring>
#include <optional>
#include <vector>

using json = nlohmann::json;

namespace Webserver {

// Frees a RenderedImage's deep-copied framebuffer on every exit from the
// scope it guards, including an exception thrown while encoding it.
// RenderedImage itself exposes free() rather than a destructor, since
// it is passed and copied by value elsewhere without always owning a
// deep copy; this file does own one, so it wraps it in RAII locally.
struct FrameGuard {
	RenderedImage& frame;
	~FrameGuard()
	{
		frame.free();
	}
};

static std::vector<uint8_t> convert_to_rgb888(const RenderedImage& image)
{
	const auto w = image.params.width;
	const auto h = image.params.height;
	std::vector<uint8_t> rgb(w * h * 3);

	for (int y = 0; y < h; y++) {
		const auto* src_row = image.image_data + y * image.pitch;
		auto* dst_row       = rgb.data() + y * w * 3;

		switch (image.params.pixel_format) {
		case PixelFormat::Indexed8:
			for (int x = 0; x < w; x++) {
				const auto idx     = src_row[x];
				dst_row[x * 3 + 0] = image.palette[idx].red;
				dst_row[x * 3 + 1] = image.palette[idx].green;
				dst_row[x * 3 + 2] = image.palette[idx].blue;
			}
			break;
		case PixelFormat::BGRX32_ByteArray:
			for (int x = 0; x < w; x++) {
				dst_row[x * 3 + 0] = src_row[x * 4 + 2]; // R
				dst_row[x * 3 + 1] = src_row[x * 4 + 1]; // G
				dst_row[x * 3 + 2] = src_row[x * 4 + 0]; // B
			}
			break;
		case PixelFormat::BGR24_ByteArray:
			for (int x = 0; x < w; x++) {
				dst_row[x * 3 + 0] = src_row[x * 3 + 2]; // R
				dst_row[x * 3 + 1] = src_row[x * 3 + 1]; // G
				dst_row[x * 3 + 2] = src_row[x * 3 + 0]; // B
			}
			break;
		case PixelFormat::RGB555_Packed16:
			for (int x = 0; x < w; x++) {
				const auto px = reinterpret_cast<const uint16_t*>(
				        src_row)[x];
				dst_row[x * 3 + 0] = static_cast<uint8_t>(
				        ((px >> 10) & 0x1F) * 255 / 31);
				dst_row[x * 3 + 1] = static_cast<uint8_t>(
				        ((px >> 5) & 0x1F) * 255 / 31);
				dst_row[x * 3 + 2] = static_cast<uint8_t>(
				        (px & 0x1F) * 255 / 31);
			}
			break;
		case PixelFormat::RGB565_Packed16:
			for (int x = 0; x < w; x++) {
				const auto px = reinterpret_cast<const uint16_t*>(
				        src_row)[x];
				dst_row[x * 3 + 0] = static_cast<uint8_t>(
				        ((px >> 11) & 0x1F) * 255 / 31);
				dst_row[x * 3 + 1] = static_cast<uint8_t>(
				        ((px >> 5) & 0x3F) * 255 / 63);
				dst_row[x * 3 + 2] = static_cast<uint8_t>(
				        (px & 0x1F) * 255 / 31);
			}
			break;
		default: std::memset(dst_row, 0, w * 3); break;
		}
	}
	return rgb;
}

RenderedImage CropView(const RenderedImage& image, const int x, const int y,
                       const int w, const int h)
{
	const auto frame_w = image.params.width;
	const auto frame_h = image.params.height;

	if (w < 1 || h < 1) {
		throw std::invalid_argument("crop_w and crop_h must be at least 1");
	}
	if (x < 0 || y < 0 || x > frame_w - w || y > frame_h - h) {
		throw std::invalid_argument(
		        "crop rectangle (" + std::to_string(x) + "," +
		        std::to_string(y) + "," + std::to_string(w) + "," +
		        std::to_string(h) + ") does not fit inside the " +
		        std::to_string(frame_w) + "x" +
		        std::to_string(frame_h) + " frame");
	}

	// Sharing image_data/pitch/palette rather than deep-copying: every
	// row/column this view can ever address is a strict subset of what
	// the bounds check above already proved lies inside the original
	// allocation, so no new bounds reasoning is needed for the pointer
	// rebase below.
	RenderedImage view         = image;
	const auto bytes_per_pixel = static_cast<int>(
	        (get_bits_per_pixel(image.params.pixel_format) + 7) / 8);
	view.image_data += static_cast<ptrdiff_t>(y) * image.pitch +
	                   static_cast<ptrdiff_t>(x) * bytes_per_pixel;
	view.params.width  = w;
	view.params.height = h;
	return view;
}

// Downscales `image` by an integer divisor with a box filter (each
// divisor x divisor block of source pixels averages into one output
// pixel), applied to the RGB888 buffer rather than the native pixel
// format - one implementation regardless of video mode. divisor <= 1
// is a no-op copy.
Rgb888Buffer prepare_rgb888(const RenderedImage& image, const int divisor)
{
	auto rgb     = convert_to_rgb888(image);
	const auto w = image.params.width;
	const auto h = image.params.height;

	if (divisor <= 1) {
		return Rgb888Buffer{std::move(rgb), w, h};
	}

	const auto out_w = w / divisor;
	const auto out_h = h / divisor;
	if (out_w < 1 || out_h < 1) {
		throw std::invalid_argument("scale is too large for this frame's size");
	}

	Rgb888Buffer out;
	out.width  = out_w;
	out.height = out_h;
	out.pixels.resize(static_cast<size_t>(out_w) * out_h * 3);

	for (int y = 0; y < out_h; y++) {
		auto* dst_row = out.pixels.data() +
		                static_cast<size_t>(y) * out_w * 3;
		for (int x = 0; x < out_w; x++) {
			uint32_t sum[3] = {0, 0, 0};
			for (int dy = 0; dy < divisor; dy++) {
				const auto* src_row = rgb.data() +
				                      static_cast<size_t>(
				                              y * divisor + dy) *
				                              w * 3;
				for (int dx = 0; dx < divisor; dx++) {
					const auto* px = src_row +
					                 static_cast<size_t>(
					                         x * divisor + dx) *
					                         3;
					sum[0] += px[0];
					sum[1] += px[1];
					sum[2] += px[2];
				}
			}
			const auto n = static_cast<uint32_t>(divisor * divisor);
			auto* dst    = dst_row + x * 3;
			dst[0]       = static_cast<uint8_t>(sum[0] / n);
			dst[1]       = static_cast<uint8_t>(sum[1] / n);
			dst[2]       = static_cast<uint8_t>(sum[2] / n);
		}
	}
	return out;
}

namespace {
struct JpegErrorMgr {
	struct jpeg_error_mgr pub  = {};
	std::jmp_buf setjmp_buffer = {};
};
} // namespace

// libjpeg's default error_exit prints a message and calls exit(),
// terminating the whole process on any fatal libjpeg error - reachable
// from a single malformed request. Longjmp back into encode_jpeg
// instead so it becomes an ordinary C++ exception.
static void jpeg_error_exit(j_common_ptr cinfo)
{
	auto* err = reinterpret_cast<JpegErrorMgr*>(cinfo->err);
	std::longjmp(err->setjmp_buffer, 1);
}

static std::string encode_jpeg(Rgb888Buffer rgb, int quality = 98)
{
	const auto w = rgb.width;
	const auto h = rgb.height;

	struct jpeg_compress_struct cinfo = {};
	JpegErrorMgr jerr                 = {};
	cinfo.err                         = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit               = jpeg_error_exit;

	// Declared (and zero-initialised) before setjmp so the error branch
	// below can always safely free() them - free(nullptr) is a no-op -
	// regardless of how far encoding got before failing.
	unsigned char* buf     = nullptr;
	unsigned long buf_size = 0;

	// setjmp/longjmp is confined to this function's single scope: rgb
	// (the only local with a non-trivial destructor) is constructed
	// above this point (by the caller, moved in as a parameter) and
	// destroyed by encode_jpeg's normal return or unwind, never skipped
	// by the jump target below.
	if (setjmp(jerr.setjmp_buffer)) {
		jpeg_destroy_compress(&cinfo);
		free(buf);
		throw std::runtime_error("JPEG encoding failed");
	}

	jpeg_create_compress(&cinfo);
	jpeg_mem_dest(&cinfo, &buf, &buf_size);

	cinfo.image_width      = w;
	cinfo.image_height     = h;
	cinfo.input_components = 3;
	cinfo.in_color_space   = JCS_RGB;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, quality, TRUE);
	jpeg_start_compress(&cinfo, TRUE);

	while (cinfo.next_scanline < cinfo.image_height) {
		auto* row = rgb.pixels.data() + cinfo.next_scanline * w * 3;
		jpeg_write_scanlines(&cinfo, &row, 1);
	}

	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);

	std::string result(reinterpret_cast<char*>(buf), buf_size);
	free(buf);
	return result;
}

namespace {
struct PngErrorState {
	std::jmp_buf setjmp_buffer = {};
};
} // namespace

// libpng's default error handler prints a message and calls abort() when
// no setjmp target was registered, so one failed encode would take the
// emulator down with it. Jump back into write_png instead, same idea as
// jpeg_error_exit above.
static void png_error_exit(png_structp png_ptr, png_const_charp)
{
	auto* state = static_cast<PngErrorState*>(png_get_error_ptr(png_ptr));
	std::longjmp(state->setjmp_buffer, 1);
}

static void png_ignore_warning(png_structp, png_const_charp) {}

static void write_png_to_buffer(png_structp png_ptr, png_bytep data, png_size_t length)
{
	auto* out = static_cast<std::string*>(png_get_io_ptr(png_ptr));

	// A bad_alloc must not unwind through libpng's C frames. Report it
	// the way libpng expects instead, once the handler has been left.
	bool failed = false;
	try {
		out->append(reinterpret_cast<char*>(data), length);
	} catch (...) {
		failed = true;
	}
	if (failed) {
		png_error(png_ptr, "out of memory");
	}
}

// All of the libpng calls that can fail, in a function of their own so
// the longjmp never crosses a local with a destructor. False on any
// libpng error; the caller owns and destroys the structs either way.
static bool write_png(png_structp png_ptr, png_infop info_ptr,
                      PngErrorState& error_state, const uint8_t* pixels,
                      const int w, const int h, const int level)
{
	if (setjmp(error_state.setjmp_buffer)) {
		return false;
	}

	png_set_IHDR(png_ptr,
	             info_ptr,
	             static_cast<png_uint_32>(w),
	             static_cast<png_uint_32>(h),
	             8,
	             PNG_COLOR_TYPE_RGB,
	             PNG_INTERLACE_NONE,
	             PNG_COMPRESSION_TYPE_DEFAULT,
	             PNG_FILTER_TYPE_DEFAULT);

	png_set_compression_level(png_ptr, level);
	png_write_info(png_ptr, info_ptr);

	const auto row_bytes = static_cast<size_t>(w) * 3;
	for (int y = 0; y < h; ++y) {
		png_write_row(png_ptr, pixels + static_cast<size_t>(y) * row_bytes);
	}

	png_write_end(png_ptr, nullptr);
	return true;
}

std::string EncodePng(const Rgb888Buffer& rgb, const int level)
{
	const auto w = rgb.width;
	const auto h = rgb.height;

	if (w < 1 || h < 1 ||
	    rgb.pixels.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 3) {
		throw std::runtime_error("PNG encoding failed: empty or short image");
	}

	std::string result;
	PngErrorState error_state;

	auto* png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING,
	                                        &error_state,
	                                        png_error_exit,
	                                        png_ignore_warning);
	if (!png_ptr) {
		throw std::runtime_error("PNG encoding failed");
	}
	auto* info_ptr = png_create_info_struct(png_ptr);
	if (!info_ptr) {
		png_destroy_write_struct(&png_ptr, nullptr);
		throw std::runtime_error("PNG encoding failed");
	}

	png_set_write_fn(png_ptr, &result, write_png_to_buffer, nullptr);

	const bool ok = write_png(
	        png_ptr, info_ptr, error_state, rgb.pixels.data(), w, h, level);

	png_destroy_write_struct(&png_ptr, &info_ptr);

	if (!ok) {
		throw std::runtime_error("PNG encoding failed");
	}
	return result;
}

std::string EncodeRaw(const RenderedImage& image)
{
	const auto w      = static_cast<uint32_t>(image.params.width);
	const auto h      = static_cast<uint32_t>(image.params.height);
	const auto pf     = static_cast<uint8_t>(image.params.pixel_format);
	const auto is_pal = image.is_paletted();
	const uint16_t pal_count = is_pal ? 256 : 0;

	// Always tightly packed (width * bytes_per_pixel, no source
	// padding), and always the row count actually copied below -
	// distinct from image.pitch, which is the source's own row
	// stride and, for a horizontally cropped view (CropView), wider
	// than what a single row of this output actually needs.
	const auto bytes_per_pixel = static_cast<uint32_t>(
	        (get_bits_per_pixel(image.params.pixel_format) + 7) / 8);
	const auto row_bytes = w * bytes_per_pixel;
	const auto pitch     = static_cast<int32_t>(row_bytes);

	const auto data_size    = static_cast<size_t>(h) * row_bytes;
	const auto header_size  = sizeof(w) + sizeof(h) + sizeof(pitch) +
	                          sizeof(pf) + sizeof(pal_count);
	const auto palette_size = static_cast<size_t>(pal_count * 3);

	std::string result;
	result.resize(header_size + palette_size + data_size);
	auto* p = result.data();

	std::memcpy(p, &w, sizeof(w));
	p += sizeof(w);
	std::memcpy(p, &h, sizeof(h));
	p += sizeof(h);
	std::memcpy(p, &pitch, sizeof(pitch));
	p += sizeof(pitch);
	std::memcpy(p, &pf, sizeof(pf));
	p += sizeof(pf);
	std::memcpy(p, &pal_count, sizeof(pal_count));
	p += sizeof(pal_count);

	if (is_pal) {
		for (int i = 0; i < pal_count; i++) {
			*p++ = image.palette[i].red;
			*p++ = image.palette[i].green;
			*p++ = image.palette[i].blue;
		}
	}

	// Row by row, using the source's own pitch as the stride between
	// rows: a cropped view's pitch is still the original (wider) row
	// stride, so a single contiguous copy would pull in the next
	// row's leading bytes instead of stopping at row_bytes.
	for (uint32_t y = 0; y < h; y++) {
		const auto* src_row = image.image_data +
		                      static_cast<ptrdiff_t>(y) * image.pitch;
		std::memcpy(p, src_row, row_bytes);
		p += row_bytes;
	}

	return result;
}

static const char* pixel_format_name(PixelFormat pf)
{
	switch (pf) {
	case PixelFormat::Indexed8: return "Indexed8";
	case PixelFormat::RGB555_Packed16: return "RGB555_Packed16";
	case PixelFormat::RGB565_Packed16: return "RGB565_Packed16";
	case PixelFormat::BGR24_ByteArray: return "BGR24_ByteArray";
	case PixelFormat::BGRX32_ByteArray: return "BGRX32_ByteArray";
	default: return "Unknown";
	}
}

// --- ETags (video/frame, video/frame/info, video/text) ---

std::string FormatEtag(const uint64_t hash)
{
	return format_str("%016llx", static_cast<unsigned long long>(hash));
}

bool EtagMatches(std::string_view raw_if_none_match, const uint64_t hash)
{
	if (raw_if_none_match.empty()) {
		return false;
	}
	// RFC 7232 requires ETags to be quoted; accepted unquoted too,
	// matching the If-Match precedent already in
	// WriteMemoryCommand::Put (memory.cpp).
	if (raw_if_none_match.size() >= 2 && raw_if_none_match.starts_with('"') &&
	    raw_if_none_match.ends_with('"')) {
		raw_if_none_match.remove_prefix(1);
		raw_if_none_match.remove_suffix(1);
	}
	return raw_if_none_match == FormatEtag(hash);
}

uint64_t RepresentationEtag(const uint64_t content_hash, const std::string_view variant)
{
	return Fnv1aHash(reinterpret_cast<const uint8_t*>(variant.data()),
	                 variant.size(),
	                 content_hash);
}

std::optional<FrameFormat> ParseFrameFormat(const std::string_view value)
{
	if (value == "jpeg") {
		return FrameFormat::Jpeg;
	}
	if (value == "png") {
		return FrameFormat::Png;
	}
	if (value == "raw") {
		return FrameFormat::Raw;
	}
	return std::nullopt;
}

static uint64_t hash_int(const uint64_t seed, const int value)
{
	const auto bits        = static_cast<uint32_t>(value);
	const uint8_t bytes[4] = {
	        static_cast<uint8_t>(bits & 0xff),
	        static_cast<uint8_t>((bits >> 8) & 0xff),
	        static_cast<uint8_t>((bits >> 16) & 0xff),
	        static_cast<uint8_t>((bits >> 24) & 0xff),
	};
	return Fnv1aHash(bytes, sizeof(bytes), seed);
}

uint64_t HashScreenText(const ScreenText& screen)
{
	auto hash = Fnv1aHash(screen.text_dos);
	hash      = hash_int(hash, screen.is_text_mode ? 1 : 0);
	hash      = hash_int(hash, screen.bios_mode);
	hash      = hash_int(hash, screen.columns);
	hash      = hash_int(hash, screen.rows);
	hash      = hash_int(hash, screen.page);
	hash      = hash_int(hash, screen.cursor_row);
	hash      = hash_int(hash, screen.cursor_col);
	return hash;
}

static std::string quote_etag(const uint64_t hash)
{
	return "\"" + FormatEtag(hash) + "\"";
}

static std::string get_if_none_match(const httplib::Request& req)
{
	if (!req.has_header("If-None-Match")) {
		return {};
	}
	return std::string(req.get_header_value("If-None-Match"));
}

struct AcquiredFrame {
	RenderedImage image = {};
	// RENDER_HashImage of `image`: what frame_hash reports and what a
	// wait on screen_change compares against.
	uint64_t frame_hash = 0;
	// frame_hash narrowed to the representation being served.
	uint64_t etag = 0;
};

static void send_not_modified(httplib::Response& res, const uint64_t etag)
{
	res.status = httplib::StatusCode::NotModified_304;
	res.set_header("ETag", quote_etag(etag));
}

// Acquires the frame matching req's 'mode', or returns nullopt having
// already written the full response itself: a 503 when no frame is
// available, or a 304 when If-None-Match already matches. `variant`
// names the representation the caller is about to build from the frame
// (see RepresentationEtag).
//
// The ETag is always computed from the very copy that gets served. For
// the default (raw/shared) source the precomputed hash of the live
// frame (RENDER_GetSharedFrameHash) is only a shortcut: a match skips
// the deep copy, but a tag sent with a body never comes from it, since
// the frame can be replaced between reading that hash and taking the
// copy. mode=rendered has no precomputed hash - a 304 there still pays
// the up-to-2s forced-present wait; it only saves the encode and
// transfer.
static std::optional<AcquiredFrame> AcquireFrame(const httplib::Request& req,
                                                 httplib::Response& res,
                                                 const std::string_view variant)
{
	const auto source = ParseFrameSource(req.get_param_value("mode"));
	const auto if_none_match = get_if_none_match(req);

	AcquiredFrame result;

	if (source == FrameSource::Rendered) {
		// Long enough for the forced present to come around even at
		// low frame rates; a paused or minimized emulator times out.
		constexpr auto RenderedFrameTimeout = std::chrono::milliseconds(2000);

		auto rendered = GetRenderedFrameTap().RequestAndWait(
		        RenderedFrameTimeout);
		if (!rendered) {
			res.status = 503;
			json err;
			err["error"] = "No rendered frame available (nothing is being presented)";
			send_json(res, err);
			return std::nullopt;
		}
		result.image = *rendered;
	} else {
		if (!RENDER_HasSharedFrame()) {
			res.status = 503;
			json err;
			err["error"] = "No frame available yet";
			send_json(res, err);
			return std::nullopt;
		}

		const auto live_etag = RepresentationEtag(RENDER_GetSharedFrameHash(),
		                                          variant);
		if (EtagMatches(if_none_match, live_etag)) {
			send_not_modified(res, live_etag);
			return std::nullopt;
		}
		result.image = RENDER_GetSharedFrame();
	}

	FrameGuard guard{result.image};
	result.frame_hash = RENDER_HashImage(result.image);
	result.etag       = RepresentationEtag(result.frame_hash, variant);

	if (EtagMatches(if_none_match, result.etag)) {
		send_not_modified(res, result.etag);
		return std::nullopt;
	}

	// Ownership moves to the caller: disarm the guard's free().
	AcquiredFrame handed_over = result;
	result.image.image_data   = nullptr;
	return handed_over;
}

void VideoHandlers::GetFrame(const httplib::Request& req, httplib::Response& res)
{
	// Parse every parameter that can throw before acquiring the frame:
	// acquisition below deep-copies the framebuffer, and RenderedImage
	// frees through an explicit free() call, not a destructor, so an
	// exception between acquiring and that call would otherwise leak it
	// (num_param() on a malformed 'quality' being the likely case, and
	// the most likely request to carry a typo given how often this
	// route is polled). Validated regardless of whether the request
	// ends up a 304: a malformed parameter is the caller's mistake
	// either way.
	//
	// An unknown format used to fall through to JPEG, so a typo (or
	// 'gif') came back as a 200 with a body the caller did not ask for.
	const auto format_param = req.get_param_value("format");
	auto format             = FrameFormat::Jpeg;

	if (!format_param.empty()) {
		const auto parsed = ParseFrameFormat(format_param);
		if (!parsed) {
			throw std::invalid_argument(
			        "format must be 'jpeg', 'png' or 'raw'");
		}
		format = *parsed;
	} else {
		const auto accept = req.get_header_value("Accept");
		if (accept.find("image/png") != std::string::npos) {
			format = FrameFormat::Png;
		} else if (accept.find("application/octet-stream") !=
		           std::string::npos) {
			format = FrameFormat::Raw;
		}
	}

	// The Accept header picks the representation when 'format' is not
	// given, so a cache has to key on it.
	res.set_header("Vary", "Accept");

	int quality = 98;
	if (format == FrameFormat::Jpeg && req.has_param("quality")) {
		quality = num_param<int>(req, Source::Param, "quality", 1, 100);
	}

	// A separate knob from 'quality': PNG is lossless regardless of
	// level, this only trades encode time for size, so conflating it
	// with jpeg's visual-fidelity 'quality' would be misleading.
	int png_level = 6;
	if (format == FrameFormat::Png && req.has_param("png_level")) {
		png_level = num_param<int>(req, Source::Param, "png_level", 0, 9);
	}

	int scale = 1;
	if (req.has_param("scale")) {
		scale = num_param<int>(req, Source::Param, "scale", 1, 8);
		if (scale != 1 && scale != 2 && scale != 4 && scale != 8) {
			throw std::invalid_argument("scale must be 1, 2, 4, or 8");
		}
		// scale=1 is a no-op regardless of format (prepare_rgb888 never
		// runs for format=raw either way) - only a real scale request
		// is incompatible with raw's native, unconverted pixel data.
		if (scale != 1 && format == FrameFormat::Raw) {
			throw std::invalid_argument(
			        "scale is not supported for format=raw");
		}
	}

	const bool has_crop = req.has_param("crop_x") || req.has_param("crop_y") ||
	                      req.has_param("crop_w") || req.has_param("crop_h");
	int crop_x = 0;
	int crop_y = 0;
	int crop_w = 0;
	int crop_h = 0;
	if (has_crop) {
		if (!(req.has_param("crop_x") && req.has_param("crop_y") &&
		      req.has_param("crop_w") && req.has_param("crop_h"))) {
			throw std::invalid_argument(
			        "crop_x, crop_y, crop_w and crop_h must all be "
			        "given together");
		}
		// A generous, format-independent sanity ceiling - the real
		// bound (the acquired frame's own width/height) isn't known
		// until after acquisition below, and is enforced there by
		// CropView.
		crop_x = num_param<int>(req, Source::Param, "crop_x", 0, 65535);
		crop_y = num_param<int>(req, Source::Param, "crop_y", 0, 65535);
		crop_w = num_param<int>(req, Source::Param, "crop_w", 1, 65535);
		crop_h = num_param<int>(req, Source::Param, "crop_h", 1, 65535);
	}

	// A strong ETag promises identical bytes, and the same frame comes
	// out as different bytes for every combination of these.
	std::string variant;
	switch (format) {
	case FrameFormat::Jpeg:
		variant = "jpeg;quality=" + std::to_string(quality);
		break;
	case FrameFormat::Png:
		variant = "png;level=" + std::to_string(png_level);
		break;
	case FrameFormat::Raw: variant = "raw"; break;
	}
	variant += ";scale=" + std::to_string(scale);
	if (has_crop) {
		variant += ";crop=" + std::to_string(crop_x) + "," +
		           std::to_string(crop_y) + "," +
		           std::to_string(crop_w) + "," + std::to_string(crop_h);
	}

	auto acquired = AcquireFrame(req, res, variant);
	if (!acquired) {
		return;
	}

	FrameGuard guard{acquired->image}; // owns and frees the real allocation

	// `view` may alias `acquired->image` directly (no crop) or share
	// its allocation through a narrower window (CropView, crop given) -
	// either way it must never itself be free()d; `guard` above owns
	// the real allocation regardless of which view is encoded below.
	const RenderedImage view =
	        has_crop ? CropView(acquired->image, crop_x, crop_y, crop_w, crop_h)
	                 : acquired->image;

	switch (format) {
	case FrameFormat::Png: {
		auto data = EncodePng(prepare_rgb888(view, scale), png_level);
		res.set_content(std::move(data), "image/png");
		break;
	}
	case FrameFormat::Raw: {
		auto data = EncodeRaw(view);
		res.set_content(std::move(data), "application/octet-stream");
		break;
	}
	case FrameFormat::Jpeg: {
		auto data = encode_jpeg(prepare_rgb888(view, scale), quality);
		res.set_content(std::move(data), "image/jpeg");
		break;
	}
	}

	// Only once there is a body for it to describe. The crop is checked
	// against the frame above and the encoders can fail; a header set
	// before that would go out with the error response.
	res.set_header("ETag", quote_etag(acquired->etag));
}

void VideoHandlers::GetFrameInfo(const httplib::Request& req, httplib::Response& res)
{
	auto acquired = AcquireFrame(req, res, "info");
	if (!acquired) {
		return;
	}

	FrameGuard guard{acquired->image};
	res.set_header("ETag", quote_etag(acquired->etag));
	const auto& frame = acquired->image;

	const auto& vm = frame.params.video_mode;

	json j;
	j["width"]        = frame.params.width;
	j["height"]       = frame.params.height;
	j["pixel_format"] = pixel_format_name(frame.params.pixel_format);
	j["pitch"]        = frame.pitch;
	j["is_paletted"]  = frame.is_paletted();
	j["frame_hash"]   = FormatEtag(acquired->frame_hash);

	j["video_mode"]["width"]             = vm.width;
	j["video_mode"]["height"]            = vm.height;
	j["video_mode"]["is_graphics_mode"]  = vm.is_graphics_mode;
	j["video_mode"]["is_double_scanned"] = vm.is_double_scanned_mode;
	j["video_mode"]["graphics_standard"] = to_string(vm.graphics_standard);
	j["video_mode"]["color_depth"]       = to_string(vm.color_depth);
	j["video_mode"]["bios_mode_number"]  = vm.bios_mode_number;

	j["rendered_double_scan"] = frame.params.rendered_double_scan;
	j["double_width"]         = frame.params.double_width;
	j["double_height"]        = frame.params.double_height;

	send_json(res, j);
}

void ScreenTextCommand::Execute()
{
	screen.bios_mode    = CurMode->mode;
	screen.is_text_mode = INT10_IsTextMode(*CurMode);

	// Cursor position is a BIOS-level concept independent of the current
	// video mode, and moves independently of the character grid - read
	// it unconditionally so it's available even when text_dos otherwise
	// stays empty below.
	//
	// Not real_readb()/CURSOR_POS_ROW(): despite the names those go
	// through the paged accessors and can fault the guest. A BIOS data
	// area the guest has unmapped reads as zeros here.
	const uint32_t bios_data  = PhysicalMake(BIOSMEM_SEG, 0);
	const auto read_bios_byte = [bios_data](const uint32_t bios_offset) {
		return static_cast<int>(
		        GuestMemory::ReadByte(bios_data + bios_offset).value_or(0));
	};
	screen.page = read_bios_byte(BIOSMEM_CURRENT_PAGE);
	// Column then row, one pair per page, as CURSOR_POS_COL/ROW read it.
	const uint32_t cursor_slot = BIOSMEM_CURSOR_POS +
	                             static_cast<uint32_t>(screen.page) * 2;
	screen.cursor_col          = read_bios_byte(cursor_slot);
	screen.cursor_row          = read_bios_byte(cursor_slot + 1);

	if (!screen.is_text_mode) {
		return;
	}

	// The geometry the text was actually read at, not a second read of
	// the BIOS data area: the guest can write the column and row counts
	// there, and only the reader knows what it clamped them to. The row
	// count is the live one (BIOSMEM_NB_ROWS, as INT10_GetTextRows has
	// it), so 43 and 50 line screens report 43 and 50; CurMode->theight
	// stays at the mode's default when only the font was changed
	// (INT 10h AX=1112h).
	auto text_screen = Lua::ReadTextScreen();
	screen.columns   = text_screen.geometry.columns;
	screen.rows      = text_screen.geometry.rows;
	screen.text_dos  = std::move(text_screen.text);
}

void ScreenTextCommand::Get(const httplib::Request& req, httplib::Response& res)
{
	ScreenTextCommand cmd;
	cmd.WaitForCompletion();
	const auto& screen = cmd.screen;

	// Hashed on the web thread over the raw CP437 bytes, before UTF-8
	// conversion: cheap (a screen's worth of text), and keeps the hash
	// stable regardless of how the conversion step evolves.
	//
	// The ETag covers every field of the body. The text alone is not
	// enough: the cursor moves without the text changing, and in a
	// graphics mode the text is always empty.
	const auto etag = HashScreenText(screen);
	res.set_header("ETag", quote_etag(etag));

	if (EtagMatches(get_if_none_match(req), etag)) {
		res.status = httplib::StatusCode::NotModified_304;
		return;
	}

	json j;
	j["is_text_mode"] = screen.is_text_mode;
	j["bios_mode"]    = screen.bios_mode;
	j["columns"]      = screen.columns;
	j["rows"]         = screen.rows;
	j["page"]         = screen.page;
	j["cursor_row"]   = screen.cursor_row;
	j["cursor_col"]   = screen.cursor_col;
	// Text only, unlike the ETag: this is the value a screen_change
	// wait takes as its baseline_hash.
	j["text_hash"] = FormatEtag(Fnv1aHash(screen.text_dos));

	// CP437 screen codes to UTF-8 so box-drawing and shade glyphs survive
	// the JSON round-trip instead of being dropped as invalid bytes.
	// WithControlCodes keeps the row-separating newlines as line breaks.
	j["text"] = dos_to_utf8(screen.text_dos,
	                        DosStringConvertMode::WithControlCodes);

	send_json(res, j);
}

} // namespace Webserver
