// This file is part of the dosbox-automation Project.
// License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
//

#include "webserver/video.h"

#include <gtest/gtest.h>

using Webserver::EtagMatches;
using Webserver::FormatEtag;

namespace {

TEST(FormatEtagTest, ProducesSixteenLowercaseHexDigits)
{
	const auto etag = FormatEtag(0x1a);
	ASSERT_EQ(etag.size(), 16u);
	EXPECT_EQ(etag, "000000000000001a");
}

TEST(FormatEtagTest, ZeroHashFormatsAsAllZeroes)
{
	EXPECT_EQ(FormatEtag(0), "0000000000000000");
}

TEST(FormatEtagTest, MaxHashFormatsWithoutTruncation)
{
	EXPECT_EQ(FormatEtag(0xFFFFFFFFFFFFFFFFULL), "ffffffffffffffff");
}

TEST(EtagMatchesTest, EmptyHeaderNeverMatches)
{
	// The absent-header case: get_if_none_match() (video.cpp) returns
	// "" when there is no If-None-Match header at all, and that must
	// never be treated as a match against any hash.
	EXPECT_FALSE(EtagMatches("", 0));
	EXPECT_FALSE(EtagMatches("", 0x1234));
}

TEST(EtagMatchesTest, MatchesUnquotedValue)
{
	EXPECT_TRUE(EtagMatches("000000000000001a", 0x1a));
}

TEST(EtagMatchesTest, MatchesQuotedValue)
{
	// RFC 7232 requires ETags to be quoted; accept them quoted.
	EXPECT_TRUE(EtagMatches("\"000000000000001a\"", 0x1a));
}

TEST(EtagMatchesTest, RejectsDifferentHash)
{
	EXPECT_FALSE(EtagMatches("000000000000001a", 0x1b));
	EXPECT_FALSE(EtagMatches("\"000000000000001a\"", 0x1b));
}

TEST(EtagMatchesTest, RejectsAWeakOrMalformedQuoting)
{
	// A single stray quote character must not be stripped as if it
	// were a matched pair - EtagMatches should just fail the compare.
	EXPECT_FALSE(EtagMatches("\"000000000000001a", 0x1a));
	EXPECT_FALSE(EtagMatches("000000000000001a\"", 0x1a));
}

TEST(EtagMatchesTest, RejectsCaseMismatch)
{
	// FormatEtag always produces lowercase hex; an uppercase candidate
	// must not be treated as equivalent.
	EXPECT_FALSE(EtagMatches("000000000000001A", 0x1a));
}

} // namespace

#include "gui/render/render_shared.h"

#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Webserver::EncodePng;
using Webserver::FrameFormat;
using Webserver::HashScreenText;
using Webserver::ParseFrameFormat;
using Webserver::RepresentationEtag;
using Webserver::Rgb888Buffer;
using Webserver::ScreenText;

// -- RepresentationEtag --

TEST(RepresentationEtagTest, EmptyVariantIsTheContentHashItself)
{
	EXPECT_EQ(RepresentationEtag(0x0123456789abcdefULL, ""),
	          0x0123456789abcdefULL);
}

TEST(RepresentationEtagTest, DifferentRepresentationsOfOneFrameDiffer)
{
	const uint64_t frame = 0x0123456789abcdefULL;
	const auto jpeg = RepresentationEtag(frame, "jpeg;quality=98;scale=1");
	const auto png  = RepresentationEtag(frame, "png;level=6;scale=1");
	const auto raw  = RepresentationEtag(frame, "raw;scale=1");
	const auto scaled = RepresentationEtag(frame, "jpeg;quality=98;scale=2");
	const auto cropped = RepresentationEtag(frame,
	                                        "jpeg;quality=98;scale=1;crop=0,0,8,8");

	EXPECT_NE(jpeg, png);
	EXPECT_NE(jpeg, raw);
	EXPECT_NE(png, raw);
	EXPECT_NE(jpeg, scaled);
	EXPECT_NE(jpeg, cropped);
	EXPECT_NE(jpeg, frame);
}

TEST(RepresentationEtagTest, SameRepresentationOfDifferentFramesDiffers)
{
	EXPECT_NE(RepresentationEtag(1, "png;level=6;scale=1"),
	          RepresentationEtag(2, "png;level=6;scale=1"));
}

TEST(RepresentationEtagTest, IsStableForTheSameInput)
{
	EXPECT_EQ(RepresentationEtag(42, "raw;scale=1"),
	          RepresentationEtag(42, "raw;scale=1"));
}

// -- ParseFrameFormat --

TEST(ParseFrameFormatTest, AcceptsTheThreeDocumentedNames)
{
	EXPECT_EQ(ParseFrameFormat("jpeg"), FrameFormat::Jpeg);
	EXPECT_EQ(ParseFrameFormat("png"), FrameFormat::Png);
	EXPECT_EQ(ParseFrameFormat("raw"), FrameFormat::Raw);
}

TEST(ParseFrameFormatTest, RejectsEverythingElse)
{
	// Each of these used to come back as a JPEG with a 200.
	EXPECT_FALSE(ParseFrameFormat("").has_value());
	EXPECT_FALSE(ParseFrameFormat("gif").has_value());
	EXPECT_FALSE(ParseFrameFormat("PNG").has_value());
	EXPECT_FALSE(ParseFrameFormat("png ").has_value());
	EXPECT_FALSE(ParseFrameFormat("image/png").has_value());
	EXPECT_FALSE(ParseFrameFormat(std::string("png\0raw", 7)).has_value());
	EXPECT_FALSE(ParseFrameFormat(std::string(100000, 'p')).has_value());
}

// -- HashScreenText --

ScreenText MakeScreen()
{
	ScreenText screen;
	screen.is_text_mode = true;
	screen.columns      = 80;
	screen.rows         = 25;
	screen.bios_mode    = 3;
	screen.text_dos     = "C:\\>\n";
	return screen;
}

TEST(HashScreenTextTest, SameScreenSameHash)
{
	EXPECT_EQ(HashScreenText(MakeScreen()), HashScreenText(MakeScreen()));
}

TEST(HashScreenTextTest, ACursorMoveChangesTheHash)
{
	// The text is byte for byte the same; hashing only the text answered
	// 304 here and the client never saw the cursor move.
	const auto before    = MakeScreen();
	auto moved_col       = before;
	moved_col.cursor_col = 5;
	auto moved_row       = before;
	moved_row.cursor_row = 5;

	EXPECT_NE(HashScreenText(before), HashScreenText(moved_col));
	EXPECT_NE(HashScreenText(before), HashScreenText(moved_row));
	// Row 5 column 0 is not column 5 row 0.
	EXPECT_NE(HashScreenText(moved_col), HashScreenText(moved_row));
}

TEST(HashScreenTextTest, EveryOtherReportedFieldChangesTheHash)
{
	const auto base = MakeScreen();

	auto other = base;
	other.page = 1;
	EXPECT_NE(HashScreenText(base), HashScreenText(other));

	other         = base;
	other.columns = 40;
	EXPECT_NE(HashScreenText(base), HashScreenText(other));

	other      = base;
	other.rows = 50;
	EXPECT_NE(HashScreenText(base), HashScreenText(other));

	other = base;
	other.text_dos += "x";
	EXPECT_NE(HashScreenText(base), HashScreenText(other));
}

TEST(HashScreenTextTest, GraphicsModesAreToldApart)
{
	// The text is empty in every graphics mode, so its hash alone was
	// one constant for all of them.
	ScreenText mode_13h;
	mode_13h.bios_mode = 0x13;
	ScreenText mode_12h;
	mode_12h.bios_mode = 0x12;
	ScreenText empty_text_mode;
	empty_text_mode.bios_mode    = 0x13;
	empty_text_mode.is_text_mode = true;

	EXPECT_NE(HashScreenText(mode_13h), HashScreenText(mode_12h));
	EXPECT_NE(HashScreenText(mode_13h), HashScreenText(empty_text_mode));
}

// -- EncodePng --

Rgb888Buffer MakeRgb(const int width, const int height)
{
	Rgb888Buffer rgb;
	rgb.width  = width;
	rgb.height = height;
	rgb.pixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 3,
	                  0x7f);
	return rgb;
}

TEST(EncodePngTest, ProducesAPngStream)
{
	const auto png = EncodePng(MakeRgb(4, 3));
	ASSERT_GE(png.size(), 8u);
	EXPECT_EQ(png.substr(0, 8), std::string("\x89PNG\r\n\x1a\n", 8));
	// Width and height, big-endian, at the start of IHDR.
	EXPECT_EQ(png.substr(16, 8), std::string("\0\0\0\x04\0\0\0\x03", 8));
}

TEST(EncodePngTest, RejectsAnEmptyImageInsteadOfAborting)
{
	// libpng rejects a zero dimension, and with no error handler set it
	// answered by calling abort().
	EXPECT_THROW(EncodePng(MakeRgb(0, 0)), std::runtime_error);
	EXPECT_THROW(EncodePng(MakeRgb(0, 4)), std::runtime_error);
	EXPECT_THROW(EncodePng(MakeRgb(4, 0)), std::runtime_error);
	EXPECT_THROW(EncodePng(Rgb888Buffer{{}, -1, -1}), std::runtime_error);
}

TEST(EncodePngTest, RejectsAPixelBufferShorterThanTheClaimedSize)
{
	auto rgb = MakeRgb(4, 4);
	rgb.pixels.resize(rgb.pixels.size() - 1);
	EXPECT_THROW(EncodePng(rgb), std::runtime_error);

	rgb.pixels.clear();
	EXPECT_THROW(EncodePng(rgb), std::runtime_error);
}

TEST(EncodePngTest, ALibpngErrorBecomesAnException)
{
	// Past the up-front checks and into libpng's own: it refuses a
	// width over its user limit (1 million pixels) at png_set_IHDR.
	Rgb888Buffer rgb;
	rgb.width  = 2'000'000;
	rgb.height = 1;
	rgb.pixels.assign(static_cast<size_t>(rgb.width) * 3, 0);
	EXPECT_THROW(EncodePng(rgb), std::runtime_error);

	// The encoder is still usable afterwards.
	EXPECT_NO_THROW(EncodePng(MakeRgb(2, 2)));
}

// -- RENDER_HashImage --

// 4x2 image with a pitch two bytes wider than a row; the padding is
// filled with `padding`.
RenderedImage MakeIndexedImage(const uint8_t padding = 0)
{
	RenderedImage image       = {};
	image.params.width        = 4;
	image.params.height       = 2;
	image.params.pixel_format = PixelFormat::Indexed8;
	image.pitch               = 6;
	image.image_data          = new uint8_t[12];
	std::memset(image.image_data, padding, 12);
	for (int y = 0; y < 2; ++y) {
		for (int x = 0; x < 4; ++x) {
			image.image_data[y * image.pitch + x] = static_cast<uint8_t>(
			        y * 4 + x);
		}
	}
	return image;
}

TEST(RenderHashImageTest, SameImageSameHash)
{
	auto a = MakeIndexedImage();
	auto b = MakeIndexedImage();
	EXPECT_EQ(RENDER_HashImage(a), RENDER_HashImage(b));
	a.free();
	b.free();
}

TEST(RenderHashImageTest, APaletteChangeAloneChangesTheHash)
{
	// A fade or colour cycle: not one pixel index changes. Hashing the
	// pixels only kept the ETag still and clients polling with
	// If-None-Match got 304 for the whole fade.
	auto image        = MakeIndexedImage();
	const auto before = RENDER_HashImage(image);

	image.palette[3].green = 0x40;
	const auto faded       = RENDER_HashImage(image);
	EXPECT_NE(before, faded);

	image.palette[255].blue = 0x01;
	EXPECT_NE(faded, RENDER_HashImage(image));
	image.free();
}

TEST(RenderHashImageTest, ThePaletteIsIgnoredForDirectColourFormats)
{
	RenderedImage image       = {};
	image.params.width        = 2;
	image.params.height       = 2;
	image.params.pixel_format = PixelFormat::BGRX32_ByteArray;
	image.pitch               = 8;
	image.image_data          = new uint8_t[16]();

	const auto before    = RENDER_HashImage(image);
	image.palette[0].red = 0xff;
	EXPECT_EQ(before, RENDER_HashImage(image));
	image.free();
}

TEST(RenderHashImageTest, APixelChangeChangesTheHash)
{
	auto image        = MakeIndexedImage();
	const auto before = RENDER_HashImage(image);
	image.image_data[image.pitch + 3] ^= 0x01;
	EXPECT_NE(before, RENDER_HashImage(image));
	image.free();
}

TEST(RenderHashImageTest, TheSameBytesInAnotherShapeHashDifferently)
{
	RenderedImage wide       = {};
	wide.params.width        = 4;
	wide.params.height       = 2;
	wide.params.pixel_format = PixelFormat::Indexed8;
	wide.pitch               = 4;
	wide.image_data          = new uint8_t[8]();

	RenderedImage tall = wide;
	tall.params.width  = 2;
	tall.params.height = 4;
	tall.pitch         = 2;

	EXPECT_NE(RENDER_HashImage(wide), RENDER_HashImage(tall));
	wide.free();
}

TEST(RenderHashImageTest, RowPaddingIsNotPartOfThePicture)
{
	auto clean = MakeIndexedImage(0x00);
	auto dirty = MakeIndexedImage(0xee);
	EXPECT_EQ(RENDER_HashImage(clean), RENDER_HashImage(dirty));
	clean.free();
	dirty.free();
}

TEST(RenderHashImageTest, AnImageWithoutDataDoesNotCrash)
{
	RenderedImage image       = {};
	image.params.width        = 320;
	image.params.height       = 200;
	image.params.pixel_format = PixelFormat::Indexed8;
	image.pitch               = 320;
	EXPECT_NO_FATAL_FAILURE(RENDER_HashImage(image));

	image.params.width  = -5;
	image.params.height = -5;
	EXPECT_NO_FATAL_FAILURE(RENDER_HashImage(image));
}

} // namespace
