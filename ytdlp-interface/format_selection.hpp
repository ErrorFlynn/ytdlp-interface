#pragma once

#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace format_selection
{
	// Nana's position(true) counts only visible columns and terminates
	// when called on a hidden column. Walk the complete header in storage
	// order and read the original IDs instead. Keep the existing config
	// format: order[original ID] is the position including hidden columns.
	template<class List>
	std::vector<int> column_order(List &list)
	{
		const auto n = list.column_size();
		std::vector<int> order(n, -1);
		for(size_t pos = 0; pos < n; ++pos)
		{
			const auto id = list.column_at(pos, true).position(false);
			if(id >= n || order[id] != -1) return {};
			order[id] = static_cast<int>(pos);
		}
		return order;
	}

	template<class List>
	void restore_columns(List &list, const std::vector<int> &order)
	{
		const auto n = list.column_size();
		if(order.size() != n) return;
		std::vector<size_t> ids(n, n);
		for(size_t id = 0; id < n; ++id)
		{
			const auto pos = static_cast<size_t>(order[id]);
			if(pos >= n || ids[pos] != n) return;
			ids[pos] = id;
		}
		// Fix one position at a time so later moves preserve earlier ones.
		for(size_t pos = 0; pos < n; ++pos)
			if(list.column_at(pos, true).position(false) != ids[pos])
				list.move_column(ids[pos], pos);
	}

	// Only the download runs off the UI thread. A late result belongs to
	// this one future, even after closing and reopening the formats window.
	template<class Fetch>
	std::future<std::string> fetch_thumbnail(std::string url, Fetch fetch)
	{
		std::packaged_task<std::string()> task(
			[url = std::move(url), fetch = std::move(fetch)] { return fetch(url); });
		auto bytes = task.get_future();
		std::thread(std::move(task)).detach();
		return bytes;
	}

	template<class List, class Pos>
	bool audio_header(List &list, const Pos &pos)
	{
		return !pos.empty() && pos.is_category() && pos.cat < list.size_categ() &&
			pos.cat != 0 && list.at(pos.cat).text() == "Audio only";
	}

	// Categories without rows are removed. A video-only row can therefore
	// be in category 1 or 2. Never assume an audio category precedes it.
	template<class List, class Item>
	void choose(List &list, Item item, bool multi)
	{
		const auto pos = item.pos();
		if(pos.empty() || pos.is_category() || pos.cat >= list.size_categ()) return;
		const bool audio = pos.cat && list.at(pos.cat).text() == "Audio only";
		for(size_t c = 0; c < list.size_categ(); ++c)
		{
			auto group = list.at(c);
			const bool other_audio = c && group.text() == "Audio only";
			if(audio && (multi || (c != 0 && !other_audio))) continue;
			if(!audio && other_audio && (multi || pos.cat != 0)) continue;
			for(auto other : group)
				if(other != item && other.checked()) other.check(false);
		}
	}
}
