#include "../gui.hpp"
#include "../format_selection.hpp"


void GUI::fm_formats()
{
	using namespace nana;
	using ::widgets::theme;
	const auto url = qurl;
	auto available = [&] {
		return !url.empty() && !thr_queue_remove.joinable() && !clearing_completed &&
			bottoms.contains(url) && bottoms.at(url).queue_info_ready;
	};
	if(!available()) return;
	auto &source = bottoms.at(url);
	if(source.is_scplaylist && (!source.playlist_info.contains("entries") ||
		!source.playlist_info["entries"].is_array() || source.playlist_info["entries"].empty())) return;
	// The queue may change while the modal window pumps messages.
	auto vidinfo = source.is_scplaylist ? source.playlist_info["entries"][0] : source.vidinfo;
	if(!vidinfo.contains("formats") || !vidinfo["formats"].is_array()) return;
	const bool youtube = source.is_ytlink;

	themed_form fm {nullptr, *this, {}, appear::decorate<appear::minimize, appear::sizable>{}};
	fm.caption(title + " - manual selection of formats");
	fm.bgcolor(theme::fmbg);
	fm.snap(conf.cbsnap);
	fm.div(R"(
			vert margin=20
				<info weight=180 
					<switchable weight=320 <thumb> <thumb_label>> <weight=20>
					<vert
						<l_title weight=27> <weight=10>
						<sep1 weight=3> <weight=10>
						<weight=28 <l_dur weight=45%> <weight=10> <l_durtext> >
						<weight=28 <l_chap weight=45%> <weight=10> <l_chaptext> >
						<weight=28 <l_upl weight=45%> <weight=10> <l_upltext> >
						<weight=28 <l_date weight=45%> <weight=10> <l_datetext> > <weight=15>
						<sep2 weight=3>
					>
				>
				<weight=20> <cb_streams weight=25>
				<weight=20> <list> <weight=20>
				<weight=35 <><btncancel weight=420> <weight=20> <btnok weight=420><>>
		)");

	::widgets::Title l_title {fm};
	::widgets::Label l_dur {fm, "Duration:"}, l_chap {fm, "Chapters:"},
		l_upl {fm, "Uploader:"}, l_date {fm, "Upload date:"};
	::widgets::Text l_durtext {fm, ""}, l_chaptext {fm, ""}, l_upltext {fm, ""}, l_datetext {fm, ""};
	nana::picture thumb {fm};
	::widgets::thumb_label thumb_label {fm};
	::widgets::Separator sep1 {fm}, sep2 {fm};
	::widgets::cbox cb_streams {fm, "Select multiple audio formats to merge into .mkv file as audio tracks "
		"(this passes --audio-multistreams to yt-dlp)"};
	::widgets::Listbox list {fm, nullptr, true};
	::widgets::Button btnok {fm, "Use the selected format(s)"}, btncancel {fm, "Let yt-dlp choose the best formats (default)"};

	fm["l_title"] << l_title;
	fm["l_dur"] << l_dur;
	fm["l_durtext"] << l_durtext;
	fm["l_chap"] << l_chap;
	fm["l_chaptext"] << l_chaptext;
	fm["l_upl"] << l_upl;
	fm["l_upltext"] << l_upltext;
	fm["l_date"] << l_date;
	fm["l_datetext"] << l_datetext;
	fm["thumb"] << thumb;
	fm["thumb_label"] << thumb_label;
	fm["sep1"] << sep1;
	fm["sep2"] << sep2;
	fm["cb_streams"] << cb_streams;
	fm["list"] << list;
	fm["btncancel"] << btncancel;
	fm["btnok"] << btnok;

	thumb.stretchable(true);
	cb_streams.check(conf.audio_multistreams);

	list.sortable(false);
	list.checkable(true);
	list.enable_single(true, false);
	list.scheme().text_margin = dpi_scale(10) + (api::screen_dpi(true) > 96) * 4;
	list.append_header("format", dpi_scale(280));
	list.append_header("acodec", dpi_scale(90));
	list.append_header("vcodec", dpi_scale(90));
	list.append_header("ext", dpi_scale(50));
	list.append_header("fps", dpi_scale(32));
	list.append_header("ch", dpi_scale(50));
	list.append_header("vbr", dpi_scale(40));
	list.append_header("abr", dpi_scale(40));
	list.append_header("tbr", dpi_scale(40));
	list.append_header("asr", dpi_scale(50));
	list.append_header("filesize", dpi_scale(160));

	list.events().selected([&](const arg_listbox &arg)
	{
		if(arg.item.selected())
			arg.item.check(!arg.item.checked()).select(false);
	});

	list.events().mouse_down([&](const arg_mouse &arg)
	{
		if(conf.audio_multistreams)
		{
			auto pos {list.cast({arg.pos.x, arg.pos.y})};
			if(format_selection::audio_header(list, pos))
			{
				list.auto_draw(false);
				for(auto ip : list.at(pos.cat))
					ip.check(!ip.checked());
				list.auto_draw(true);
			}
		}
	});

	list.events().checked([&](const arg_listbox &arg)
	{
		auto item {arg.item};
		if(item.checked())
		{
			list.auto_draw(false);
			format_selection::choose(list, item, conf.audio_multistreams);
			list.auto_draw(true);
		}
		btnok.enable(!list.checked().empty());
	});

	cb_streams.events().checked([&]
	{
		conf.audio_multistreams = cb_streams.checked();
		if(!conf.audio_multistreams && list.size_categ() > 1 && list.at(1).text() == "Audio only")
		{
			list.auto_draw(false);
			int count {0};
			for(auto ip : list.at(0))
				if(ip.checked())
				{
					count++;
					break;
				}
			for(auto ip : list.at(1))
				if(ip.checked())
				{
					if(!count)
					{
						count++;
						continue;
					}
					ip.check(false);
				}
			list.auto_draw(true);
		}
	});

	btncancel.events().click([&]
	{
		if(!available()) { fm.close(); return; }
		auto item = lbq.item_from_value(url);
		if(item == lbq.empty_item) { fm.close(); return; }
		auto &bottom = bottoms.at(url);
		std::string format_id {"---"}, format_note {"---"}, ext {"---"}, filesize {"---"};
		if(bottom.use_strfmt)
		{
			if(bottom.vidinfo_contains("format_id"))
				format_id = bottom.vidinfo["format_id"];
			if(bottom.vidinfo_contains("resolution"))
				format_note = bottom.vidinfo["resolution"];
			else if(bottom.vidinfo_contains("format_note"))
				format_note = bottom.vidinfo["format_note"];
			if(bottom.vidinfo_contains("ext"))
				ext = bottom.vidinfo["ext"];
			if(bottom.vidinfo_contains("filesize"))
			{
				auto fsize {bottom.vidinfo["filesize"].get<std::uint64_t>()};
				filesize = util::int_to_filesize(fsize, false);
			}
			else if(bottom.vidinfo_contains("filesize_approx"))
			{
				auto fsize {bottom.vidinfo["filesize_approx"].get<std::uint64_t>()};
				if(bottom.vidinfo_contains("requested_formats"))
				{
					auto &reqfmt {bottom.vidinfo["requested_formats"]};
					if(reqfmt.size() == 2)
					{
						if(reqfmt[0].contains("filesize") && reqfmt[1].contains("filesize"))
							filesize = '~' + util::int_to_filesize(fsize, false);
						else filesize = "---";
					}
				}
				else filesize = '~' + util::int_to_filesize(fsize, false);
			}
			item.text(5, format_id);
			item.text(6, format_note);
			item.text(7, ext);
			item.text(8, filesize);
		}
		bottom.use_strfmt = false;
		fm.close();
	});

	auto get_int = [](const nlohmann::json &j, const std::string &key) -> std::string
	{
		return (j.contains(key) && j[key].is_number()) ? std::to_string(j[key].get<std::uint64_t>()) : "---";
	};

	auto get_string = [](const nlohmann::json &j, const std::string &key) -> std::string
	{
		return (j.contains(key) && j[key].is_string()) ? j[key].get<std::string>() : "---";
	};

	btnok.events().click([&]
	{
		if(!available()) { fm.close(); return; }
		auto item = lbq.item_from_value(url);
		if(item == lbq.empty_item) { fm.close(); return; }
		auto &bottom = bottoms.at(url);
		auto sel = list.checked();
		if(sel.empty()) return;
		auto &strfmt {bottom.strfmt}, &fmt1 {bottom.fmt1}, &fmt2 {bottom.fmt2};
		fmt1.clear();
		fmt2.clear();

		size_t vidcat {0};
		if(list.size_categ() == 3)
			vidcat = 2;
		else if(list.size_categ() == 2 && list.at(1).text() == "Video only")
			vidcat = 1;

		bool mergeall {false};
		if(vidcat == 2)
		{
			size_t cnt {0};
			for(const auto ip : list.at(1))
				if(ip.checked())
					cnt++;
			if(list.at(1).size() == cnt)
			{
				fmt2 = L"mergeall";
				mergeall = true;
			}
		}

		for(const auto &pos : sel)
		{
			auto &val {list.at(pos).value<std::wstring>()};
			if(pos.cat == vidcat || pos.cat == 0)
			{
				fmt1 = val;
				if(mergeall) break;
			}
			else if(!mergeall)
			{
				if(!fmt2.empty())
					fmt2 += '+';
				fmt2 += val;
			}
		}
		strfmt = fmt1;
		if(!fmt2.empty())
		{
			if(!strfmt.empty())
				strfmt += L'+';
			strfmt += fmt2;
		}

		conf.fmt1 = fmt1;
		conf.fmt2 = fmt2;

		if(sel.size() == 1)
		{
			auto it {std::find_if(vidinfo["formats"].begin(), vidinfo["formats"].end(), [&](const auto &el)
			{
				return get_string(el, "format_id") == nana::to_utf8(strfmt);
			})};
			std::string fsize {"---"}, fmt_note, ext, fmtid;
			if(it != vidinfo["formats"].end())
			{
				auto &fmt {*it};
				if(fmt.contains("filesize") && fmt["filesize"].is_number())
					fsize = util::int_to_filesize(fmt["filesize"].get<std::uint64_t>(), false);
				else if(fmt.contains("filesize_approx") && fmt["filesize_approx"].is_number())
					fsize = util::int_to_filesize(fmt["filesize_approx"].get<std::uint64_t>(), false);
				if(list.at(sel.front().cat).text() == "Audio only")
					fmt_note = get_string(fmt, "format_note");
				else fmt_note = get_string(fmt, "resolution");
				ext = get_string(fmt, "ext");
				fmtid = get_string(fmt, "format_id");
				item.text(5, fmtid);
				item.text(6, fmt_note);
				item.text(7, ext);
				if(fsize != "---")
					fsize = '~' + fsize;
				item.text(8, fsize);
			}
		}
		else
		{
			auto begin {vidinfo["formats"].begin()}, end {vidinfo["formats"].end()};
			auto it1 {std::find_if(begin, end, [&](const auto &el)
			{
				return get_string(el, "format_id") == nana::to_utf8(fmt1);
			})};
			auto it2 {std::find_if(begin, end, [&](const auto &el)
			{
				return get_string(el, "format_id") == nana::to_utf8(fmt2.substr(0, fmt2.find('+')));
			})};

			if(it1 != end && it2 != end)
			{
				std::string fsize, fsize1 {"---"}, fsize2 {"---"}, fmt_note, ext;
				std::uint64_t size1 {0}, size2 {0};
				if(it1->contains("filesize") && (*it1)["filesize"].is_number())
					size1 = (*it1)["filesize"].get<std::uint64_t>();
				else if(it1->contains("filesize_approx") && (*it1)["filesize_approx"].is_number())
					size1 = (*it1)["filesize_approx"].get<std::uint64_t>();
				fmt_note = get_string(*it1, "resolution");
				ext = get_string(*it1, "ext");
				if(size1) fsize1 = util::int_to_filesize(size1, false);

				if(it2->contains("filesize") && (*it2)["filesize"].is_number())
					size2 = (*it2)["filesize"].get<std::uint64_t>();
				else if(it2->contains("filesize_approx") && (*it2)["filesize_approx"].is_number())
					size2 = (*it2)["filesize_approx"].get<std::uint64_t>();
				if(size2) fsize2 = util::int_to_filesize(size2, false);
				if(size1 && size2)
					fsize = '~' + util::int_to_filesize(size1 + size2, false);
				else fsize = "---";

				item.text(5, strfmt);
				item.text(6, fmt_note);
				item.text(7, ext);
				item.text(8, fsize);
			}
		}

		bottom.use_strfmt = true;
		if(bottom.using_custom_fmt())
		{
			::widgets::msgbox mbox {fm, "Warning: conflicting -f arguments"};
			std::string text {"The \"Custom arguments\" checkbox is checked, and \"-f\" is present as a custom argument.\n\n"
				"If you don't uncheck that checkbox, the \"-f\" custom argument will override the selection you have made here."};
			mbox.icon(nana::msgbox::icon_warning);
			(mbox << text)();
		}
		fm.close();
	});

	btnok.enabled(false);
	thumb.transparent(true);

	std::string thumb_url, title {"[title missing]"};
	if(vidinfo["title"].is_string())
		title = vidinfo["title"];
	if(!youtube)
	{
		if(vidinfo["thumbnail"].is_string())
			thumb_url = vidinfo["thumbnail"];
		thumb.stretchable(true);
		thumb.align(align::center, align_v::center);
	}
	else if(vidinfo["thumbnails"].is_array())
	{
		for(const auto &el : vidinfo["thumbnails"])
		{
			const auto candidate = get_string(el, "url");
			if(candidate.find("mqdefault.jpg") != std::string::npos)
			{
				thumb_url = candidate;
				break;
			}
			if(thumb_url.empty() && candidate.find("mqdefault_live.jpg") != std::string::npos)
				thumb_url = candidate;
		}
	}

	l_title.caption(title);
	list.append({"Audio only", "Video only"});

	int dur {0};
	const bool live = vidinfo["is_live"] == true || vidinfo["live_status"] == "is_live";
	if(!live && vidinfo["duration"].is_number())
		dur = vidinfo["duration"];
	int hr {(dur / 60) / 60}, min {(dur / 60) % 60}, sec {dur % 60};
	if(dur < 60) sec = dur;
	std::string durstr {live ? "live" : "---"};
	if(dur)
	{
		std::stringstream ss;
		ss.width(2);
		ss.fill('0');
		if(hr)
		{
			ss << min;
			durstr = std::to_string(hr) + ':' + ss.str();
			ss.str("");
			ss.width(2);
			ss.fill('0');
		}
		else durstr = std::to_string(min);
		ss << sec;
		durstr += ':' + ss.str();
	}
	else if(vidinfo["duration_string"].is_string())
		durstr = vidinfo["duration_string"];
	l_durtext.caption(durstr);

	std::string strchap;
	if(vidinfo["chapters"].is_array())
		strchap = std::to_string(vidinfo["chapters"].size());
	if(strchap.empty() || strchap == "0")
		l_chaptext.caption("none");
	else l_chaptext.caption(strchap);

	if(vidinfo["uploader"].is_string())
		l_upltext.caption(std::string {vidinfo["uploader"]});
	else l_upltext.caption("---");

	std::string strdate {"---"};
	if(vidinfo["upload_date"].is_string() && vidinfo["upload_date"].get_ref<const std::string&>().size() == 8)
	{
		strdate = vidinfo["upload_date"];
		strdate = strdate.substr(0, 4) + '-' + strdate.substr(4, 2) + '-' + strdate.substr(6, 2);
	}
	l_datetext.caption(strdate);

	std::string format_id1, format_id2;
	if(vidinfo["format_id"].is_string())
	{
		std::string format_id {vidinfo["format_id"]};
		auto pos(format_id.find('+'));
		if(pos != -1)
		{
			format_id1 = format_id.substr(0, pos);
			format_id2 = format_id.substr(pos + 1);
		}
		else format_id1 = format_id;
	}

	list.auto_draw(false);
	std::vector<bool> colmask(11, false);
	for(auto &fmt : vidinfo["formats"])
	{
		if(!fmt.is_object() || !fmt["format"].is_string() || !fmt["format_id"].is_string()) continue;
		std::string format {fmt["format"]}, acodec, vcodec, ext, fps, chan, vbr, abr, tbr, asr, filesize {"---"};
		if(format.find("storyboard") == -1)
		{
			abr = get_int(fmt, "abr");
			vbr = get_int(fmt, "vbr");
			tbr = get_int(fmt, "tbr");
			asr = get_int(fmt, "asr");
			fps = get_int(fmt, "fps");
			chan = get_int(fmt, "audio_channels");
			ext = get_string(fmt, "ext");
			acodec = get_string(fmt, "acodec");
			vcodec = get_string(fmt, "vcodec");
			if(fmt.contains("filesize") && fmt["filesize"].is_number())
				filesize = util::int_to_filesize(fmt["filesize"].get<std::uint64_t>(), conf.cb_formats_fsize_bytes);
			else if(fmt.contains("filesize_approx") && fmt["filesize_approx"].is_number())
				filesize = "~" + util::int_to_filesize(fmt["filesize_approx"].get<std::uint64_t>(), conf.cb_formats_fsize_bytes);
			unsigned catidx {0};
			if(acodec == "none")
				catidx = 2; // video only
			else if(vcodec == "none")
				catidx = 1; // audio only
			//if(catidx == 0 && fmt.contains("language") && fmt["language"].is_string())
			//	format += " (" + fmt["language"].get<std::string>() + ")";
			list.at(catidx).append({format, acodec, vcodec, ext, fps, chan, vbr, abr, tbr, asr, filesize});
			auto idstr {to_wstring(fmt["format_id"].get<std::string>())};
			auto item {list.at(catidx).back()};
			item.value(idstr);
			if(conf.audio_multistreams)
			{
				using namespace std;
				wstringstream ss {conf.fmt2};
				vector<wstring> ids;
				wstring fmt;
				while(getline(ss, fmt, L'+'))
					ids.push_back(fmt);
				if(find(ids.begin(), ids.end(), idstr) != ids.end() || idstr == conf.fmt1)
					list.at(catidx).back().select(true);
			}
			else if(idstr == conf.fmt1 || idstr == conf.fmt2)
				list.at(catidx).back().select(true);
			if(!format_id1.empty() && format_id1 == to_utf8(idstr))
				item.text(0, format + " *");
			if(!format_id2.empty() && format_id2 == to_utf8(idstr))
				item.text(0, format + " *");
			for(int n {1}; n < 11; n++)
			{
				const auto text {item.text(n)};
				if(!colmask[n] && text != "---" && text != "none")
					colmask[n] = true;
			}
		}
	}

	for(int n {1}; n < 11; n++)
		list.column_at(n).visible(colmask[n]);

	if(list.size_categ() == 3)
	{
		if(list.at(2).size() == 0)
			list.erase(2);
		if(list.at(1).size() == 0)
			list.erase(1);
	}

	list.refresh_theme();
	auto columns_width {list.fit_column_content()};
	format_selection::restore_columns(list, conf.fmtlist_col_order);
	list.auto_draw(true);

	std::future<std::string> preview;
	nana::timer preview_timer;
	fm.events().unload([&]
	{
		preview_timer.stop();
		conf.fmtlist_col_order = format_selection::column_order(list);
	});

	fm.theme_callback([&](bool dark)
	{
		apply_theme(dark);
		fm.bgcolor(theme::fmbg);
		return false;
	});

	if(conf.cbtheme == 2)
		fm.system_theme(true);
	else fm.dark_theme(conf.cbtheme == 0);
	fm.center(std::max((unsigned)util::scale(1000), columns_width + util::scale(41) + 25), util::scale(std::max(429.0 + list.item_count() * 20.5, double(600))), false);
	api::track_window_size(fm, dpi_scale_size(900, 600), false);

	auto show_message = [&](const std::string &message) {
		thumb_label.caption(message);
		fm.get_place().field_display("thumb_label", true);
		fm.collocate();
	};
	fm.collocate();
	if(thumb_url.empty())
		show_message("thumbnail not available");
	else
	{
		// Only the dialog's UI thread touches Nana. The download has no
		// reference to the dialog and may finish after it closes.
		preview_timer.interval(std::chrono::milliseconds(50));
		preview_timer.elapse([&] {
			if(!preview.valid() || preview.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
			preview_timer.stop();
			try
			{
				auto data = preview.get();
				if(data.empty()) { show_message("error downloading thumbnail"); return; }
				paint::image img;
				img.open(data.data(), data.size());
				if(img.empty()) show_message("thumbnail format unsupported");
				else thumb.load(img);
			}
			catch(const std::exception &e) { show_message(e.what()); }
		});
		try
		{
			preview = format_selection::fetch_thumbnail(std::move(thumb_url), [](const std::string &url) {
				std::string error;
				auto data = util::get_inet_res(url, &error);
				if(data.empty() && !error.empty()) throw std::runtime_error(error);
				return data;
			});
			preview_timer.start();
		}
		catch(const std::exception &) { show_message("error downloading thumbnail"); }
	}
	fm.modality();
	preview_timer.stop();
}