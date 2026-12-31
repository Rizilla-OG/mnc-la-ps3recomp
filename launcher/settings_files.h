// The two kinds of settings files that the game reads. Both keep what we don't know: a comment, or an option somebody
// wrote in by hand.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// launch.cfg: one NAME=value per line, for start.sh. A line that starts with # does nothing. When a name is there
// twice, start.sh takes the first one.
class LaunchOptions
{
  public:
	// Reads the file. When there is none yet, it starts from the original that comes with the game.
	void Load(const std::filesystem::path &file, const std::filesystem::path &original);
	bool Save() const;

	std::optional<std::string> Get(std::string_view name) const;
	// Puts the option where its example is in the file, or at the end.
	void Set(std::string_view name, std::string_view value);
	// Makes the option's lines do nothing. They stay in the file as an example.
	void Remove(std::string_view name);
	std::vector<std::pair<std::string, std::string>> All() const;

  private:
	std::filesystem::path path;
	std::vector<std::string> lines;
};

// graphics.cfg and online.cfg: a name, a space and a value on each line. The game reads them itself.
class NamedValues
{
  public:
	void Load(const std::filesystem::path &file);
	bool Save() const;

	std::optional<std::string> Get(std::string_view name) const;
	void Set(std::string_view name, std::string_view value);
	void Remove(std::string_view name);

  private:
	std::filesystem::path path;
	std::vector<std::pair<std::string, std::string>> values;
};

// Whether start.sh takes a name for one of the game's options.
bool IsOptionName(std::string_view name);
