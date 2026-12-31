// Tests for settings_files.cpp. Writes only into a folder of its own in the system's temporary folder.

#include "settings_files.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

namespace
{

int failures = 0;

void
Check(const bool isTrue, const char *const what)
{
	if (!isTrue)
	{
		printf("FAILED: %s\n", what);
		failures++;
	}
}

std::string
TextOf(const std::filesystem::path &path)
{
	std::ifstream file(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(file), {});
}

void
Write(const std::filesystem::path &path, const char *const text)
{
	std::ofstream(path, std::ios::binary) << text;
}

void
TestLaunchOptions(const std::filesystem::path &folder)
{
	const std::filesystem::path file = folder / "new folder" / "launch.cfg";
	const std::filesystem::path original = folder / "original.cfg";
	Write(original, "# A comment with a = in it.\n\n#MNC_TRAFFIC=100\nPS3_LANG=de\r\n PS3_TITLE = a b \nPS3_LANG=fr\nnonsense\n");

	LaunchOptions options;
	options.Load(file, original);
	Check(options.Get("PS3_LANG") == "de", "the first of two lines counts, without the end of a Windows line");
	Check(options.Get("PS3_TITLE") == " a b ", "a value keeps its spaces, as in start.sh");
	Check(!options.Get("MNC_TRAFFIC"), "an example is not set");
	Check(!options.Get("# A comment with a "), "a comment is no option");
	Check(options.All().size() == 3, "all lines that do something");

	options.Set("MNC_TRAFFIC", "200");
	options.Set("PS3_LANG", "it");
	options.Set("MNC_WEATHER", "2");
	Check(options.Save(), "the folder is made");
	Check(TextOf(file) == "# A comment with a = in it.\n\nMNC_TRAFFIC=200\nPS3_LANG=it\n PS3_TITLE = a b \nnonsense\nMNC_WEATHER=2\n", "set in place of the example, once, or at the end");

	options.Load(file, original);
	options.Remove("MNC_TRAFFIC");
	options.Remove("PS3_TITLE");
	options.Remove("NOT_THERE");
	Check(!options.Get("MNC_TRAFFIC") && !options.Get("PS3_TITLE") && options.Get("PS3_LANG") == "it", "removed, and nothing else");
	options.Set("MNC_TRAFFIC", "50");
	Check(options.Save() && TextOf(file).find("\nMNC_TRAFFIC=50\n") != std::string::npos && TextOf(file).find("#MNC_TRAFFIC") == std::string::npos, "set again in the same place");

	const std::filesystem::path link = folder / "link.cfg";
	std::filesystem::create_symlink(file, link);
	options.Load(link, original);
	options.Set("MNC_WEATHER", "3");
	Check(options.Save() && std::filesystem::is_symlink(link) && TextOf(file).find("MNC_WEATHER=3") != std::string::npos, "a link stays a link");
}

void
TestNamedValues(const std::filesystem::path &folder)
{
	const std::filesystem::path file = folder / "graphics.cfg";
	Write(file, "resolution 200\nsomething_new 7\nshadows 2\n");
	NamedValues values;
	values.Load(file);
	Check(values.Get("resolution") == "200" && !values.Get("vsync"), "values are read");
	values.Set("resolution", "300");
	values.Set("vsync", "0");
	values.Remove("shadows");
	Check(values.Save() && TextOf(file) == "resolution 300\nsomething_new 7\nvsync 0\n", "unknown names stay");
	values.Load(folder / "not there");
	Check(!values.Get("resolution"), "no file, no values");
}

void
TestOptionNames()
{
	Check(IsOptionName("MNC_TRAFFIC") && IsOptionName("PS3RECOMP_VK_DEVICE") && IsOptionName("SDL_VIDEODRIVER"), "our options");
	Check(!IsOptionName("PATH") && !IsOptionName("LD_PRELOAD") && !IsOptionName("MNC_") && !IsOptionName("MNC_a") && !IsOptionName(""), "nothing else");
}

} // namespace

int
main()
{
	std::string pattern = (std::filesystem::temp_directory_path() / "test_settings_files.XXXXXX").string();
	if (mkdtemp(pattern.data()) == nullptr)
	{
		perror("mkdtemp");
		return 1;
	}
	const std::filesystem::path folder = pattern;
	TestLaunchOptions(folder);
	TestNamedValues(folder);
	TestOptionNames();
	std::filesystem::remove_all(folder);
	printf("%d failed\n", failures);
	return failures == 0 ? 0 : 1;
}
