#include "settings_files.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <system_error>

namespace
{

std::string_view
WithoutSpaces(std::string_view text)
{
	constexpr std::string_view Spaces = " \t\r";
	const size_t first = text.find_first_not_of(Spaces);
	return first == std::string_view::npos ? std::string_view() : text.substr(first, text.find_last_not_of(Spaces) - first + 1);
}

// The parts of a NAME=value line. None for a comment, an empty line and anything else.
std::optional<std::pair<std::string_view, std::string_view>>
OptionOf(const std::string_view line)
{
	const size_t equals = line.find('=');
	const std::string_view name = WithoutSpaces(line.substr(0, equals));
	if (equals == std::string_view::npos || name.empty() || name.front() == '#')
	{
		return std::nullopt;
	}
	return std::pair(name, line.substr(equals + 1));
}

// Whether a line is the example for an option: the same with a # in front.
bool
IsExampleOf(const std::string_view line, const std::string_view name)
{
	const std::string_view text = WithoutSpaces(line);
	const auto option = !text.empty() && text.front() == '#' ? OptionOf(text.substr(1)) : std::nullopt;
	return option && option->first == name;
}

// Writes a file as a whole: it is either the old one or the new one, also when the disk is full.
bool
WriteFile(const std::filesystem::path &path, const std::string &text)
{
	std::error_code failed;
	std::filesystem::create_directories(path.parent_path(), failed);
	// A link stays a link, and the file it leads to is written.
	const std::filesystem::path linked = std::filesystem::weakly_canonical(path, failed);
	const std::filesystem::path target = failed ? path : linked;
	std::filesystem::path draft = target;
	draft += ".new";
	{
		std::ofstream file(draft, std::ios::binary);
		file << text;
		file.close();
		if (!file)
		{
			std::filesystem::remove(draft, failed);
			return false;
		}
	}
	std::filesystem::rename(draft, target, failed);
	return !failed;
}

} // namespace

void
LaunchOptions::Load(const std::filesystem::path &file, const std::filesystem::path &original)
{
	path = file;
	lines.clear();
	std::ifstream input(std::filesystem::exists(file) ? file : original);
	for (std::string line; std::getline(input, line);)
	{
		if (!line.empty() && line.back() == '\r')
		{
			line.pop_back();
		}
		lines.push_back(line);
	}
}

bool
LaunchOptions::Save() const
{
	std::string text;
	for (const std::string &line : lines)
	{
		text += line + '\n';
	}
	return WriteFile(path, text);
}

std::optional<std::string>
LaunchOptions::Get(const std::string_view name) const
{
	for (const std::string &line : lines)
	{
		const auto option = OptionOf(line);
		if (option && option->first == name)
		{
			return std::string(option->second);
		}
	}
	return std::nullopt;
}

void
LaunchOptions::Set(const std::string_view name, const std::string_view value)
{
	const std::string wanted = std::string(name) + '=' + std::string(value);
	const auto isSet = [name](const std::string &line)
	{
		const auto option = OptionOf(line);
		return option && option->first == name;
	};
	auto place = std::find_if(lines.begin(), lines.end(), isSet);
	if (place == lines.end())
	{
		place = std::find_if(lines.begin(), lines.end(), [name](const std::string &line)
			{ return IsExampleOf(line, name); });
	}
	if (place == lines.end())
	{
		lines.push_back(wanted);
		return;
	}
	*place = wanted;
	// A second line with the name would only be confusing.
	lines.erase(std::remove_if(place + 1, lines.end(), isSet), lines.end());
}

void
LaunchOptions::Remove(const std::string_view name)
{
	for (std::string &line : lines)
	{
		const auto option = OptionOf(line);
		if (option && option->first == name)
		{
			line.insert(0, "#");
		}
	}
}

std::vector<std::pair<std::string, std::string>>
LaunchOptions::All() const
{
	std::vector<std::pair<std::string, std::string>> all;
	for (const std::string &line : lines)
	{
		if (const auto option = OptionOf(line))
		{
			all.emplace_back(option->first, option->second);
		}
	}
	return all;
}

void
NamedValues::Load(const std::filesystem::path &file)
{
	path = file;
	values.clear();
	std::ifstream input(file);
	for (std::string name, value; input >> name >> value;)
	{
		Set(name, value);
	}
}

bool
NamedValues::Save() const
{
	std::string text;
	for (const auto &[name, value] : values)
	{
		text += name + ' ' + value + '\n';
	}
	return WriteFile(path, text);
}

std::optional<std::string>
NamedValues::Get(const std::string_view name) const
{
	const auto known = std::find_if(values.begin(), values.end(), [name](const auto &entry)
		{ return entry.first == name; });
	return known != values.end() ? std::optional(known->second) : std::nullopt;
}

void
NamedValues::Set(const std::string_view name, const std::string_view value)
{
	const auto known = std::find_if(values.begin(), values.end(), [name](const auto &entry)
		{ return entry.first == name; });
	if (known != values.end())
	{
		known->second = value;
	}
	else
	{
		values.emplace_back(name, value);
	}
}

void
NamedValues::Remove(const std::string_view name)
{
	std::erase_if(values, [name](const auto &entry)
		{ return entry.first == name; });
}

// The same rule as option_names in packaging/start.sh.
bool
IsOptionName(const std::string_view name)
{
	constexpr std::array<std::string_view, 9> Beginnings = {"MNC_", "PS3_", "PS3RECOMP_", "PAD_", "SDL_", "SPU_", "SPURS_", "VK_", "RSX_"};
	return std::any_of(Beginnings.begin(), Beginnings.end(), [name](const std::string_view beginning)
		{ return name.starts_with(beginning) && name.size() > beginning.size() &&
				 name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_", beginning.size()) == std::string_view::npos; });
}
