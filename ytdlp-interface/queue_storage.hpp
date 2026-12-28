#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <cerrno>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winerror.h>
#endif

#include "json.hpp"

namespace queue_storage
{
	namespace fs = std::filesystem;
	using nlohmann::json;

	inline std::mutex error_mutex;
	inline std::string first_error;

	inline bool report(const fs::path &path, const std::string &detail)
	{
		const auto bytes = path.u8string();
		std::lock_guard<std::mutex> lock(error_mutex);
		if(first_error.empty())
			first_error = std::string(bytes.begin(), bytes.end()) + "\n" + detail;
		return false;
	}

	inline std::string error_message()
	{
		std::lock_guard<std::mutex> lock(error_mutex);
		return first_error;
	}

	// A queue item can contain arbitrary bytes in subprocess output or text
	// supplied by the UI. Keep those bytes intact across restarts.
	inline std::string dump_item(const json &record)
	{
		try { return record.dump(); }
		catch(const json::type_error &e)
		{
			if(e.id != 316) throw;
		}

		static constexpr char digits[] = "0123456789abcdef";
		auto bytes = json::to_msgpack(record);
		std::string hex;
		hex.reserve(bytes.size() * 2);
		for(auto byte : bytes)
		{
			hex += digits[byte >> 4];
			hex += digits[byte & 15];
		}
		return json{{"msgpack_hex", std::move(hex)}}.dump();
	}

	inline json unpack_item(json record)
	{
		if(!record.contains("msgpack_hex")) return record;
		const auto &field = record.at("msgpack_hex");
		if(!field.is_string()) return {};
		const auto &hex = field.get_ref<const std::string &>();
		if(hex.size() % 2) return {};
		constexpr std::string_view digits = "0123456789abcdef";
		std::vector<std::uint8_t> bytes;
		bytes.reserve(hex.size() / 2);
		for(std::size_t i = 0; i < hex.size(); i += 2)
		{
			auto hi = digits.find(hex[i]), lo = digits.find(hex[i + 1]);
			if(hi == digits.npos || lo == digits.npos) return {};
			bytes.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
		}
		return json::from_msgpack(bytes, true, false);
	}

	// Each store instance is short-lived. Coordinate access to a given file
	// across workers without blocking the whole queue during a sharing retry.
	inline std::mutex &file_mutex(const fs::path &path)
	{
		static std::array<std::mutex, 64> locks;
		return locks[fs::hash_value(path) % locks.size()];
	}

	inline bool file_matches(const fs::path &path, std::string_view bytes)
	{
		std::ifstream file {path, std::ios::binary | std::ios::ate};
		if(!file || file.tellg() != static_cast<std::streamoff>(bytes.size())) return false;
		file.seekg(0);
		char buffer[8192];
		while(!bytes.empty())
		{
			const auto count = (std::min)(bytes.size(), sizeof buffer);
			if(!file.read(buffer, count) || bytes.substr(0, count) != std::string_view(buffer, count))
				return false;
			bytes.remove_prefix(count);
		}
		return file.peek() == std::char_traits<char>::eof() && file.eof() && !file.bad();
	}

	inline bool write_json(const fs::path &path, const json &data, int indent = -1, bool item = false)
	{
		std::string bytes;
		try { bytes = item ? dump_item(data) : data.dump(indent > 0 ? indent : -1); }
		catch(const json::exception &e) { return report(path, e.what()); }

		// Protect both the comparison and the shared .tmp file. The comparison
		// stream must be closed before trying to replace its destination.
		std::lock_guard lock {file_mutex(path)};
		if(file_matches(path, bytes)) return true;
		auto temporary = path;
		temporary += ".tmp";
		std::error_code ec;
		std::ofstream file {temporary, std::ios::binary | std::ios::trunc};
		if(!file) return report(temporary, "Opening temporary file, errno " + std::to_string(errno));
		file.write(bytes.data(), bytes.size());
		file.close();
		std::string failure;
		if(!file) failure = "Writing temporary file, errno " + std::to_string(errno);
		else
		{
			fs::rename(temporary, path, ec);
#ifdef _WIN32
			// A reader without FILE_SHARE_DELETE can briefly block either side
			// of the rename. Windows can report access denied for the destination.
			for(int delay : {20, 40, 80, 160, 320})
			{
				if(ec.category() != std::system_category() ||
					(ec.value() != ERROR_SHARING_VIOLATION && ec.value() != ERROR_LOCK_VIOLATION &&
					 ec.value() != ERROR_ACCESS_DENIED)) break;
				std::this_thread::sleep_for(std::chrono::milliseconds(delay));
				fs::rename(temporary, path, ec);
			}
#endif
			if(!ec) return true;
			failure = "Replacing file, system error " + std::to_string(ec.value());
		}
		fs::remove(temporary, ec);
		return report(path, failure);
	}

	inline json read_json(const fs::path &path)
	{
		std::lock_guard lock {file_mutex(path)};
		std::ifstream file {path, std::ios::binary};
		if(!file) return {};
		try { return json::parse(file); }
		catch(const json::exception &) { return {}; }
	}

	inline std::string key(std::string_view url)
	{
		// A stable filename across versions and architectures. Readers also verify the URL.
		std::uint64_t hash {14695981039346656037ULL};
		for(unsigned char byte : url)
		{
			hash ^= byte;
			hash *= 1099511628211ULL;
		}
		std::ostringstream name;
		name << std::hex << hash;
		return name.str();
	}

	class store
	{
		fs::path directory;

		fs::path data_path(std::string_view url) const { return directory / (key(url) + ".json"); }
		fs::path done_path(std::string_view url) const { return directory / (key(url) + ".done"); }

		bool write(const fs::path &path, const json &record, bool item = false) const
		{
			std::error_code ec;
			fs::create_directories(directory, ec);
			if(ec) return report(directory, "Creating directory, system error " + std::to_string(ec.value()));
			return write_json(path, record, -1, item);
		}

	public:
		explicit store(fs::path directory) : directory {std::move(directory)} {}

		bool has_data(const std::string &url) const
		{
			std::error_code ec;
			return fs::exists(data_path(url), ec);
		}

		json read_data(const std::string &url) const
		{
			auto record = unpack_item(read_json(data_path(url)));
			if(record.is_object() && record.contains("url") && record["url"] == url && record.contains("data"))
				return std::move(record["data"]);
			return {};
		}

		bool save_data(const std::string &url, json data) const
		{
			return write(data_path(url), {{"url", url}, {"data", std::move(data)}}, true);
		}

		bool mark_done(const std::string &url) const { return write(done_path(url), url); }
		bool is_done(const std::string &url) const { return read_json(done_path(url)) == url; }

		bool clear_done(const std::string &url) const
		{
			std::error_code ec;
			std::lock_guard lock {file_mutex(done_path(url))};
			fs::remove(done_path(url), ec);
			return !ec || ec == std::errc::no_such_file_or_directory || report(done_path(url), "Removing completion record, system error " + std::to_string(ec.value()));
		}

		bool reset(const std::string &url) const
		{
			std::error_code ec;
			{
				const auto path = data_path(url);
				std::lock_guard lock {file_mutex(path)};
				fs::remove(path, ec);
			}
			if(ec && ec != std::errc::no_such_file_or_directory)
				return report(data_path(url), "Removing old data, system error " + std::to_string(ec.value()));
			return clear_done(url);
		}

		void prune(const std::unordered_set<std::string> &keep) const
		{
			std::error_code ec;
			for(fs::directory_iterator it {directory, ec}, end; !ec && it != end; it.increment(ec))
			{
				const auto path {it->path()};
				const auto ext {path.extension()};
				const auto record {ext == ".tmp" ? path.stem() : path.filename()};
				if((record.extension() == ".json" || record.extension() == ".done") &&
					!keep.contains(record.stem().string()))
				{
					std::error_code remove_error;
					std::lock_guard lock {file_mutex(directory / record)};
					fs::remove(path, remove_error);
				}
			}
		}
	};
}