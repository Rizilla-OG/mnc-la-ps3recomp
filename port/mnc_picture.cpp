// mnc: small pictures with text, see mnc_picture.h.

#include "mnc_picture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>

void
Picture::Blend(int x, int y, const Color &color, float coverage)
{
	if (x < 0 || y < 0 || x >= width || y >= height)
		return;
	uint8_t *const pixel = &bytes[(static_cast<size_t>(y) * width + x) * 4];
	const float over = color.alpha * coverage;
	const float under = static_cast<float>(pixel[3]) / 255.0f * (1.0f - over);
	const float alpha = over + under;
	if (alpha <= 0.0f)
		return;
	const std::array<float, 3> channels = {color.red, color.green, color.blue};
	for (size_t channel = 0; channel < channels.size(); channel++)
	{
		const float below = static_cast<float>(pixel[channel]) / 255.0f;
		pixel[channel] = static_cast<uint8_t>(std::lround((channels[channel] * over + below * under) / alpha * 255.0f));
	}
	pixel[3] = static_cast<uint8_t>(std::lround(alpha * 255.0f));
}

void
Picture::FillRound(const int left, const int top, const int across, const int down, const float radius, const Color &color)
{
	const float middleX = static_cast<float>(left) + static_cast<float>(across) / 2.0f;
	const float middleY = static_cast<float>(top) + static_cast<float>(down) / 2.0f;
	for (int y = top; y < top + down; y++)
	{
		for (int x = left; x < left + across; x++)
		{
			// How far the pixel's middle is outside, seen from the circle in the nearest corner.
			const float beyondX = std::abs(static_cast<float>(x) + 0.5f - middleX) - static_cast<float>(across) / 2.0f + radius;
			const float beyondY = std::abs(static_cast<float>(y) + 0.5f - middleY) - static_cast<float>(down) / 2.0f + radius;
			const float outside = std::hypot(std::max(beyondX, 0.0f), std::max(beyondY, 0.0f)) - radius;
			Blend(x, y, color, std::clamp(0.5f - outside, 0.0f, 1.0f));
		}
	}
}

namespace
{

// The whole of a file, empty when it cannot be read.
std::vector<uint8_t>
ReadFile(const std::string &path)
{
	std::vector<uint8_t> data;
	const std::unique_ptr<FILE, int (*)(FILE *)> file(std::fopen(path.c_str(), "rb"), std::fclose);
	if (!file)
		return data;
	std::array<uint8_t, 65536> part;
	for (size_t count; (count = std::fread(part.data(), 1, part.size(), file.get())) > 0;)
		data.insert(data.end(), part.begin(), part.begin() + count);
	return data;
}

} // namespace

Font::Font()
{
	// PS3_DEV_FLASH may name several folders, with a colon between them.
	const char *const firmware = std::getenv("PS3_DEV_FLASH");
	const std::string roots = firmware ? firmware : "";
	for (size_t start = 0; start < roots.size() && !ready;)
	{
		const size_t end = std::min(roots.find(':', start), roots.size());
		ready = Open(roots.substr(start, end - start) + "/data/font/SCE-PS3-RD-R-LATIN.TTF");
		start = end + 1;
	}
	static constexpr std::array<const char *, 6> SystemFonts = {
		"/usr/share/fonts/noto/NotoSans-Regular.ttf",
		"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
		"/usr/share/fonts/TTF/DejaVuSans.ttf",
		"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
		"/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
		"/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
	};
	for (size_t i = 0; i < SystemFonts.size() && !ready; i++)
		ready = Open(SystemFonts[i]);
	if (!ready)
		std::fprintf(stderr, "[mnc] no font for notices and windows\n");
}

bool
Font::Open(const std::string &path)
{
	file = ReadFile(path);
	return !file.empty() && stbtt_InitFont(&info, file.data(), stbtt_GetFontOffsetForIndex(file.data(), 0)) != 0;
}

// Reads one character of UTF-8 and moves `at` behind it. Bytes that are not UTF-8 come out one by one.
int
NextCharacter(const std::string &text, size_t *at)
{
	const auto first = static_cast<uint8_t>(text[(*at)++]);
	const int more = first >= 0xF0 ? 3 : first >= 0xE0 ? 2
									 : first >= 0xC0   ? 1
													   : 0;
	if (more == 0 || *at + more > text.size())
		return first;
	int character = first & (0x3F >> more);
	for (int i = 0; i < more; i++)
		character = character << 6 | (static_cast<uint8_t>(text[(*at)++]) & 0x3F);
	return character;
}

float
Font::DrawLine(Picture *picture, const std::string &text, float left, float baseline, float size, const Color &color) const
{
	if (!ready)
		return 0.0f;
	const float scale = stbtt_ScaleForPixelHeight(&info, size);
	float pen = left;
	int before = 0; // the glyph before, for the pair's distance
	for (size_t at = 0; at < text.size();)
	{
		int character = NextCharacter(text, &at);
		int glyph = stbtt_FindGlyphIndex(&info, character);
		if (glyph == 0 && character == 0x2019) // the set writes this apostrophe, which not every font has
			glyph = stbtt_FindGlyphIndex(&info, '\'');
		if (before != 0)
			pen += scale * static_cast<float>(stbtt_GetGlyphKernAdvance(&info, before, glyph));
		if (picture)
		{
			const float whole = std::floor(pen);
			int width = 0, height = 0, x = 0, y = 0;
			uint8_t *const shape =
				stbtt_GetGlyphBitmapSubpixel(&info, scale, scale, pen - whole, 0.0f, glyph, &width, &height, &x, &y);
			for (int row = 0; shape && row < height; row++)
				for (int column = 0; column < width; column++)
					picture->Blend(static_cast<int>(whole) + x + column, static_cast<int>(baseline) + y + row, color,
						static_cast<float>(shape[row * width + column]) / 255.0f);
			stbtt_FreeBitmap(shape, nullptr);
		}
		int advance = 0, bearing = 0;
		stbtt_GetGlyphHMetrics(&info, glyph, &advance, &bearing);
		pen += scale * static_cast<float>(advance);
		before = glyph;
	}
	return pen - left;
}
