// mnc: small pictures with text, drawn by the CPU, for what the port shows over the game: the notice of a trophy
// (mnc_trophy_popup.cpp) and the sign-in window (mnc_sign_in_form.cpp). The renderer lays them over the finished frames.

#ifndef MNC_PICTURE_H
#define MNC_PICTURE_H

#include <stb_truetype.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct Color
{
	float red, green, blue, alpha; // 0..1, not multiplied by alpha
};

// A picture of R, G, B, A bytes, not multiplied by A, as the renderer wants it.
class Picture
{
  public:
	Picture(int pixelsAcross, int pixelsDown)
		: width(pixelsAcross), height(pixelsDown), bytes(static_cast<size_t>(pixelsAcross) * pixelsDown * 4)
	{
	}

	// Lays a colour over a pixel. `coverage`: how much of the pixel it covers, 0..1.
	void Blend(int x, int y, const Color &color, float coverage);

	// Lays a colour over a rectangle with round corners.
	void FillRound(int left, int top, int across, int down, float radius, const Color &color);

	int Width() const
	{
		return width;
	}
	int Height() const
	{
		return height;
	}
	const uint8_t *Bytes() const
	{
		return bytes.data();
	}

  private:
	int width;
	int height;
	std::vector<uint8_t> bytes;
};

// A font and the text drawing with it.
class Font
{
  public:
	// Takes the first font that is there: the console's own, from the firmware that the player's PS3_DEV_FLASH names, or
	// one of the usual fonts of a Linux system. Without any, lines stay empty.
	Font();

	// Draws a line of UTF-8 and returns how far it reaches, in pixels from `left`. A null picture only measures.
	// `size`: height of the font in pixels.
	float DrawLine(Picture *picture, const std::string &text, float left, float baseline, float size, const Color &color) const;

  private:
	bool Open(const std::string &path);

	std::vector<uint8_t> file; // `info` points into it
	stbtt_fontinfo info = {};
	bool ready = false;
};

// Reads one character of UTF-8 and moves `at` behind it. Bytes that are not UTF-8 come out one by one.
int NextCharacter(const std::string &text, size_t *at);

#endif // MNC_PICTURE_H
