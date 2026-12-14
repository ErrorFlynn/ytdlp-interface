#include "util.hpp"
#include "queue_access.hpp"
#include "log.hpp"
#include "bitextractor.hpp"
#include "bitexception.hpp"

#include <Netlistmgr.h>
#include <WinInet.h>
#include <TlHelp32.h>
#include <powrprof.h>
#include <winternl.h> // NT_SUCCESS macro

#include <iostream>
#include <codecvt>

#pragma warning (disable: 4244)
#pragma comment(lib, "winhttp.lib")

// yt-dlp uses UTF-8, but an external tool can still write malformed bytes.
static void sanitize_log_utf8(std::string &text)
{
	for(std::size_t i = 0; i < text.size();)
	{
		const auto lead = static_cast<unsigned char>(text[i]);
		if(lead < 0x80) { ++i; continue; }

		std::size_t width = 0;
		if(lead >= 0xC2 && lead <= 0xDF) width = 2;
		else if(lead >= 0xE0 && lead <= 0xEF) width = 3;
		else if(lead >= 0xF0 && lead <= 0xF4) width = 4;

		if(width && width <= text.size() - i)
		{
			const auto second = static_cast<unsigned char>(text[i + 1]);
			// Exclude overlong encodings, UTF-16 surrogates, and values above U+10FFFF.
			bool valid = !(lead == 0xE0 && second < 0xA0) &&
				!(lead == 0xED && second > 0x9F) &&
				!(lead == 0xF0 && second < 0x90) &&
				!(lead == 0xF4 && second > 0x8F);
			for(std::size_t n = 1; valid && n < width; ++n)
				valid = (static_cast<unsigned char>(text[i + n]) & 0xC0) == 0x80;
			if(valid) { i += width; continue; }
		}

		text[i++] = '?';
	}
}

logger g_log;
bool g_exiting;

std::string util::format_int(std::uint64_t i)
{
	std::stringstream ss;
	ss.imbue(std::locale {ss.getloc(), new Sep<char>{}});
	ss << i;
	return ss.str();
}


std::string util::format_double(double f, unsigned precision)
{
	std::stringstream ss;
	ss << std::fixed << std::setprecision(precision) << f;
	return ss.str();
}


std::string util::int_to_filesize(std::uint64_t i, bool with_bytes)
{
	double f {static_cast<double>(i)};
	std::string s, bytes {" (" + format_int(i) + ")"};
	if(i < 1024)
		s = format_int(i);
	else if(i < 1024*1024)
		s = std::to_string(i/1024) + " KB" + (with_bytes ? bytes : "");
	else if(i < 1024*1024*1024)
		s = format_double(f/(1024*1024)) + " MB" + (with_bytes ? bytes : "");
	else s = format_double(f/(1024*1024*1024)) + " GB" + (with_bytes ? bytes : "");
	return s;
}


std::string util::get_last_error_str(bool inet)
{
	std::string str(4096, '\0');
	if(inet) str.resize(FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_FROM_HMODULE, 
									   GetModuleHandleA("Wininet.dll"), GetLastError(), 0, &str.front(), 4096, 0));
	else str.resize(FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM, 0, GetLastError(), 0, &str.front(), 4096, 0));
	size_t pos {str.find_first_of("\r\n")};
	if(pos != -1)
		str.erase(pos);
	return str;
}


HWND util::hwnd_from_pid(DWORD pid)
{
	struct lparam_t { HWND hwnd {nullptr}; DWORD pid {0}; } lparam;

	WNDENUMPROC enumfn = [](HWND hwnd, LPARAM lparam) -> BOOL
	{
		auto &target {*reinterpret_cast<lparam_t*>(lparam)};
		DWORD pid {0};
		GetWindowThreadProcessId(hwnd, &pid);
		if(pid == target.pid)
		{
			target.hwnd = hwnd;
			return FALSE;
		}
		return TRUE;
	};

	lparam.pid = pid;
	EnumWindows(enumfn, reinterpret_cast<LPARAM>(&lparam));
	return lparam.hwnd;
}


std::vector<HWND> util::hwnds_from_pid(DWORD pid)
{
	struct lparam_t { std::vector<HWND> hwnds; DWORD pid {0}; } lparam;

	WNDENUMPROC enumfn = [](HWND hwnd, LPARAM lparam) -> BOOL
	{
		auto &target {*reinterpret_cast<lparam_t*>(lparam)};
		DWORD pid {0};
		GetWindowThreadProcessId(hwnd, &pid);
		if(pid == target.pid && IsWindowVisible(hwnd))
			target.hwnds.push_back(hwnd);
		return TRUE;
	};

	lparam.pid = pid;
	EnumWindows(enumfn, reinterpret_cast<LPARAM>(&lparam));
	return lparam.hwnds;
}


std::string util::run_piped_process
(
	std::wstring cmd, std::atomic_bool *working, append_callback cbappend, progress_callback cbprog, 
	std::atomic_bool *graceful_exit, std::string suppress
)
{
	const std::string strtid {"[tid " + (std::stringstream {} << std::hex << std::this_thread::get_id()).str() + "]"};
	std::wstring modpath(4096, '\0');
	modpath.resize(GetModuleFileNameW(0, &modpath.front(), modpath.size()));

	std::string ret;
	HANDLE hPipeRead, hPipeWrite;

	SECURITY_ATTRIBUTES sa {sizeof(SECURITY_ATTRIBUTES)};
	sa.bInheritHandle = TRUE;
	sa.lpSecurityDescriptor = NULL;

	if(!CreatePipe(&hPipeRead, &hPipeWrite, &sa, 0))
		return cbprog ? "failed" : ret;

	STARTUPINFOW si {sizeof(STARTUPINFOW)};
	si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
	si.hStdOutput = hPipeWrite;
	si.hStdError = hPipeWrite;
	si.wShowWindow = SW_HIDE;

	PROCESS_INFORMATION pi {0};

	BOOL res {CreateProcessW(NULL, &cmd.front(), NULL, NULL, TRUE, CREATE_NEW_CONSOLE|CREATE_NEW_PROCESS_GROUP, NULL, NULL, &si, &pi)};
	if(!res)
	{
		CloseHandle(hPipeWrite);
		CloseHandle(hPipeRead);
		return cbprog ? "failed" : ret;
	}

	auto killproc = [&] (bool quick)
	{
		if(!g_exiting)
		{
			static std::mutex mtx;
			std::lock_guard<std::mutex> lock {mtx};
			if(AttachConsole(pi.dwProcessId))
			{
				auto res {GenerateConsoleCtrlEvent(CTRL_C_EVENT, pi.dwProcessId)};
				FreeConsole();
				if(res && WaitForSingleObject(pi.hProcess, 6000) == WAIT_OBJECT_0)
				{
					if(graceful_exit)
						*graceful_exit = true;
					return;
				}
			}
		}
		auto hwnd {hwnd_from_pid(pi.dwProcessId)};
		if(hwnd)
		{
			if(IsWindow(hwnd))
				SendMessage(hwnd, WM_CLOSE, 0, 0);
			else TerminateProcess(pi.hProcess, 0);
		}
		else TerminateProcess(pi.hProcess, 0);
		if(graceful_exit)
			*graceful_exit = false;
	};

	const bool quick {cmd.find(L" -j ") != -1 || cmd.find(L" -J ") != -1};
	int playlist_complete {1}, playlist_total {0};
	std::string pending_line;
	bool procexit {false}, subs {false};
	while(!procexit)
	{
		{
			queue_access::idle_wait idle;
			procexit = WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0;
		}

		for(;;)
		{
			char buf[1024];
			DWORD dwRead = 0;
			DWORD dwAvail = 0;

			if(!::PeekNamedPipe(hPipeRead, NULL, 0, NULL, &dwAvail, NULL))
				break;

			if(!dwAvail)
			{
				if(!procexit || pending_line.empty()) break;
				buf[0] = '\n';
				dwRead = 1;
			}
			else if(!::ReadFile(hPipeRead, buf, std::min(static_cast<DWORD>(sizeof(buf) - 1), dwAvail), &dwRead, NULL) || !dwRead)
				break;

			if(working && !(*working))
			{
				killproc(quick);
				break;
			}

			buf[dwRead] = 0;
			std::string s;
			if(cbprog)
			{
				pending_line.append(buf, dwRead);
				auto end = pending_line.find_last_of("\r\n");
				if(end == std::string::npos) continue;
				std::string strbuf = pending_line.substr(0, end + 1), line;
				pending_line.erase(0, end + 1);
				sanitize_log_utf8(strbuf);
				if(strbuf.find("Writing video subtitles") != std::string::npos) subs = true;
				size_t lnstart {0}, lnend {0};
				do
				{
					line.clear();
					if(lnend != std::string::npos)
					{
						lnend = strbuf.find_first_of("\r\n", lnstart);
						if(lnend != 1)
							line = strbuf.substr(lnstart, lnend - lnstart);
						else line = strbuf.substr(lnstart);
						if(line.size()) 
							line += '\n';
						if(lnend + 1 == strbuf.size())
							lnend = -1;
						else lnstart = lnend + 1;
					}
					if(!line.empty() && (suppress.empty() || line.find(suppress) == -1))
					{
						if(cbappend && *working && line[0] == '[')
						{
							auto pos {line.find(']')};
							if(pos != -1)
							{
								auto text {line.substr(0, pos + 1)};
								if(text != "[download]" && text[1] != '#')
								{
									if(text.size() > 3 && text[1] == 'D' && text[2] == 'L' && text[3] == ':')
									{
										cbprog(-1, -1, line, -1, -1);
										continue;
									}
									if(*working)
										cbappend(text, true);
								}
								if(text == "[Exec]" && text.find("ytdlp_status") != 1)
									continue;
								if(text == "[ExtractAudio]" || text.starts_with("[Fixup") || text == "[Merger]")
									cbprog(-1, -1, text, 0, 0);
								else if(!suppress.empty())
									if(text == "[download]" && (line.find("Destination:") == 11 || line.find("has already been downloaded") != -1))
										cbprog(-1, -1, line, 0, 0);
							}
						}
						const bool line_starts_with_download {line.starts_with("[download]")},
						           playlist_progress {line_starts_with_download && line.find(" Downloading item ") == 10};
						try
						{
							const bool line_starts_with_download {line.starts_with("[download]")},
								playlist_progress {line_starts_with_download && line.find(" Downloading item ") == 10};
							if(playlist_progress)
							{
									auto pos {line.find(" of ", 28)};
									if(pos != -1)
									{
										playlist_complete = std::stod(line.substr(28, pos - 28));
										playlist_total = std::stod(line.substr(pos + 4, line.size() - pos - 1));
									}
							}
							auto pos {line.find('%')};
							if(pos != -1 && line_starts_with_download)
							{
								if(subs)
								{
									s += line;
									if(line.find("100%") != -1)
										subs = false;
								}
								else
								{
									auto pos2 {line.rfind(' ', pos) + 1};
									if(pos2 != -1)
									{
										try {
											auto percent {std::stod(line.substr(pos2, pos - pos2))};
											line.pop_back();
											if(*working)
											{
												auto pos {line.find("[download]", pos2)};
												std::string text {pos == -1 ? line.substr(pos2) : line.substr(pos2, pos-pos2)};
												cbprog(static_cast<ULONGLONG>(percent * 10), 1000, text, playlist_complete - 1, playlist_total);
											}
										} catch(...) {}
									}
								}
							}
							else if(pos != -1 && line.starts_with("[#") && line[line.size() - 2] == ']')
							{
								auto paren {line.rfind('(', pos) + 1};
								auto strpct {line.substr(paren, pos - paren)};
								auto slash {line.find('/')}, first {line.find(' ')};
								std::string text {line.substr(first, slash - first) + " of "};
								text += line.substr(slash + 1, paren - slash - 2) + " ";
								text += line.substr(paren - 1, line.rfind(']') - paren + 1);
								if(*working)
									cbprog(static_cast<ULONGLONG>(std::stod(strpct) * 10), 1000, text, playlist_complete - 1, playlist_total);
							}
							else s += line;
						}
							catch(const std::invalid_argument &) { s += line; }
							catch(const std::out_of_range &) { s += line; }
					}
				} while(lnend != -1);
			}
			else ret += buf;
			if(cbappend && working && *working)
			{
				if(s.size() > 2)
				{
					auto pos {s.find_first_not_of(" \r\n")};
					if(pos == -1)
						s.clear();
					else s = s.substr(pos);
				}
				if(s.find("frag ") == -1 || s.starts_with("[download] Destination:") || s.starts_with("[fixup"))
					cbappend(s, false);
			}
		}
		if(working && !*working)
		{
			DWORD exit_code {0};
			GetExitCodeProcess(pi.hProcess, &exit_code);
			if(exit_code == STILL_ACTIVE)
			{
				killproc(quick);
			}
			break;
		}
	}

	if(!quick || cbprog)
	{
		DWORD exit_code {STILL_ACTIVE};
		const auto got_exit_code {GetExitCodeProcess(pi.hProcess, &exit_code)};
		if(cbprog && (!procexit || !got_exit_code || exit_code != 0))
			ret = "failed";
		if(exit_code == STILL_ACTIVE)
		{
			killproc(quick);
		}
	}

	CloseHandle(hPipeWrite);
	CloseHandle(hPipeRead);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	return ret;
}


DWORD util::other_instance(std::wstring path)
{
	std::wstring modpath(4096, '\0');
	if(path.empty())
		modpath.resize(GetModuleFileNameW(0, &modpath.front(), modpath.size()));
	else modpath = path;
	auto img_name {fs::path {modpath}.filename().wstring()};

	HANDLE hSnapshot {CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
	if(hSnapshot)
	{
		PROCESSENTRY32 pe32;
		pe32.dwSize = sizeof(PROCESSENTRY32);
		if(Process32First(hSnapshot, &pe32))
		{
			DWORD curpid {GetCurrentProcessId()};
			do
			{
				if(img_name == pe32.szExeFile)
				{
					auto hproc {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pe32.th32ProcessID)};
					if(hproc)
					{
						DWORD bufsize {8192};
						std::wstring buf(bufsize, '\0');
						if(QueryFullProcessImageName(hproc, 0, &buf.front(), &bufsize))
						{
							buf.resize(bufsize);
							if(modpath == buf && pe32.th32ProcessID != curpid)
							{
								CloseHandle(hproc);
								CloseHandle(hSnapshot);
								return pe32.th32ProcessID;
							}
						}
						CloseHandle(hproc);
					}
				}
			} while(Process32Next(hSnapshot, &pe32));
		}
		CloseHandle(hSnapshot);
	}
	return 0;
}


unsigned util::close_children(bool report_only)
{
	unsigned children {0};
	std::vector<std::thread> threads;
	HANDLE hSnapshot {CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
	if(hSnapshot)
	{
		PROCESSENTRY32 pe32;
		pe32.dwSize = sizeof(PROCESSENTRY32);
		if(Process32First(hSnapshot, &pe32))
		{
			DWORD curpid {GetCurrentProcessId()};
			do
			{
				if(pe32.th32ParentProcessID == curpid)
				{
					auto hwnd {hwnd_from_pid(pe32.th32ProcessID)};
					if(hwnd)
					{
						children++;
						if(!report_only)
							threads.emplace_back([hwnd] { SendMessageA(hwnd, WM_CLOSE, 0, 0); });
					}
				}
			} while(Process32Next(hSnapshot, &pe32));
		}
		CloseHandle(hSnapshot);
	}
	for(auto &thread : threads)
		thread.join();
	return children;
}


std::wstring util::get_sys_folder(REFKNOWNFOLDERID rfid)
{
	wchar_t *res {nullptr};
	std::wstring sres;
	if(SHGetKnownFolderPath(rfid, 0, 0, &res) == S_OK)
		sres = res;
	CoTaskMemFree(res);
	return sres;
}


std::string util::get_inet_res(std::string res_url, std::string *error, bool truncate, std::string headers)
{
	std::string ret;
	if(error) error->clear();

	/*auto get_inet_error = []
	{
		std::string str(4096, '\0');
		DWORD dwerr {0}, dwsize {4096};
		if(InternetGetLastResponseInfoA(&dwerr, &str.front(), &dwsize))
			str.resize(dwsize);
		else str.clear();
		return str;
	};*/

	const char *agent {res_url.contains("github.com") ? "ytdlp-interface" : "Mozilla/5.0 (Windows NT 10.0; Win64; x64)"};
	auto hinet {InternetOpenA(agent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0)};
	if(hinet)
	{
		auto hfile {InternetOpenUrlA(hinet, res_url.data(), headers.empty() ? NULL : headers.data(), -1L, 0, 0)};
		if(hfile)
		{
			DWORD read {1};
			while(read)
			{
				std::string buf(4096, '\0');
				if(InternetReadFile(hfile, &buf.front(), buf.size(), &read))
				{
					if(read < buf.size())
						buf.resize(read);
					ret += buf;
					if(truncate) break;
				}
				else
				{
					if(error) *error = get_last_error_str(true);
					break;
				}
			}
			InternetCloseHandle(hfile);
		}
		else if(error) *error = get_last_error_str(true);
		InternetCloseHandle(hinet);
	}
	else if(error) *error = get_last_error_str(true);
	return ret;
}


std::string util::dl_inet_res(std::string res, fs::path fname, bool *working, std::function<void(unsigned)> cb)
{
	std::string ret;
	std::ofstream f {fname, std::ios::binary};
	if(!f.good())
		return "Failed to open file for writing: " + fname.string();

	auto hinet {InternetOpenA("ytdlp-interface", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0)};
	if(hinet)
	{
		auto hfile {InternetOpenUrlA(hinet, res.data(), NULL, 0, 0, 0)};
		if(hfile)
		{
			DWORD read {1};

			while(read)
			{
				if(working && !*working)
				{
					f.close();
					fs::remove(fname);
					break;
				}
				std::string buf(65535, '\0');
				if(InternetReadFile(hfile, &buf.front(), buf.size(), &read))
				{
					if(read < buf.size())
						buf.resize(read);
					f.write(buf.data(), buf.size());
					if(!f.good())
					{
						ret = "Failed writing to file: " + fname.string();
						break;
					}
					if(cb)
					{
						if(working)
						{
							if(*working)
								cb(buf.size());
						}
						else cb(buf.size());
					}
				}
				else
				{
					ret = get_last_error_str(true);
					break;
				}
			}
			InternetCloseHandle(hfile);
		}
		else ret = get_last_error_str(true);
		InternetCloseHandle(hinet);
	}
	else ret = get_last_error_str(true);

	return ret;
}


std::string util::extract_7z(fs::path arc_path, fs::path out_path, unsigned ffmpeg, bool ytdlp_interface)
{
	using namespace bit7z;

	std::wstring modpath(4096, '\0');
	modpath.resize(GetModuleFileNameW(0, &modpath.front(), modpath.size()));
	fs::path lib_path {modpath};
	lib_path.replace_filename("7z.dll");

	try
	{
		Bit7zLibrary lib {lib_path};
		BitExtractor extractor {lib, ffmpeg ? BitFormat::Zip : BitFormat::SevenZip};
		if(ffmpeg)
		{
			if(is_win7())
			{
				extractor.extractMatching(arc_path, L"ffmpeg_git\\ffmpeg.exe", out_path);
				extractor.extractMatching(arc_path, L"ffmpeg_git\\ffprobe.exe", out_path);
				if(ffmpeg > 1)
					extractor.extractMatching(arc_path, L"ffmpeg_git\\ffplay.exe", out_path);
			}
			else
			{
				extractor.extractMatching(arc_path, L"*\\bin\\ffmpeg.exe", out_path);
				extractor.extractMatching(arc_path, L"*\\bin\\ffprobe.exe", out_path);
				if(ffmpeg > 1)
					extractor.extractMatching(arc_path, L"*\\bin\\ffplay.exe", out_path);
			}
		}
		else if(ytdlp_interface)
		{
			extractor.extractMatching(arc_path, L"ytdlp-interface.exe", out_path);
		}
		else if(arc_path.string().contains("deno-"))
		{
			BitExtractor ex {lib, BitFormat::Zip};
			ex.extract(arc_path, out_path);
		}
		else extractor.extract(arc_path, out_path);
		return "";
	}
	catch(const BitException& ex)
	{
		return ex.what();
	}
}


std::wstring util::get_clipboard_text()
{
	std::wstring text;
	if(OpenClipboard(NULL))
	{
		if(IsClipboardFormatAvailable(CF_UNICODETEXT))
		{
			auto h {GetClipboardData(CF_UNICODETEXT)};
			if(h)
			{
				auto ptext {static_cast<wchar_t*>(GlobalLock(h))};
				if(ptext)
				{
					text = ptext;
					GlobalUnlock(h);
				}
			}
		}
		CloseClipboard();
	}
	return text;
}


void util::set_clipboard_text(HWND hwnd, std::wstring text)
{
	if(!text.empty() && OpenClipboard(hwnd))
	{
		if(EmptyClipboard())
		{
			HGLOBAL hmem {GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))};
			if(hmem)
			{
				auto ptext {static_cast<wchar_t*>(GlobalLock(hmem))};
				if(ptext)
				{
					wmemcpy(ptext, text.c_str(), text.size() + 1);
					GlobalUnlock(hmem);
					if(!SetClipboardData(CF_UNICODETEXT, hmem))
						GlobalFree(hmem);
				}
				else GlobalFree(hmem);
			}
		}
		CloseClipboard();
	}
}

bool util::is_dir_writable(fs::path dir)
{
	if(std::ofstream {dir / "write_test.out"}.good())
	{
		fs::remove(dir / "write_test.out");
		return true;
	}
	return false;
}


bool util::is_win7()
{
	OSVERSIONINFOEX osvi;
	ZeroMemory(&osvi, sizeof(OSVERSIONINFOEX));
	osvi.dwOSVersionInfoSize = sizeof(OSVERSIONINFOEX);
	osvi.dwMajorVersion = 6;
	osvi.dwMinorVersion = 1;

	DWORDLONG conditionMask {0};
	VER_SET_CONDITION(conditionMask, VER_MAJORVERSION, VER_EQUAL);
	VER_SET_CONDITION(conditionMask, VER_MINORVERSION, VER_EQUAL);

	return VerifyVersionInfo(&osvi, VER_MAJORVERSION | VER_MINORVERSION, conditionMask);
}


int util::scale(int val)
{
	const static double dpi {static_cast<double>(nana::API::screen_dpi(true))};
	if(dpi != 96)
		val = round(val * dpi / 96);
	return val;
};


unsigned util::scale_uint(unsigned val)
{
	const static double dpi {static_cast<double>(nana::API::screen_dpi(true))};
	if(dpi != 96)
		val = round(val * dpi / 96);
	return val;
}


util::INTERNET_STATUS util::check_inet_connection()
{
	INTERNET_STATUS connectedStatus = INTERNET_STATUS::CONNECTION_ERROR;
	HRESULT hr = S_FALSE;

	try
	{
		hr = CoInitialize(NULL);
		if(SUCCEEDED(hr))
		{
			INetworkListManager *pNetworkListManager;
			hr = CoCreateInstance(CLSID_NetworkListManager, NULL, CLSCTX_ALL, __uuidof(INetworkListManager), (LPVOID *)&pNetworkListManager);
			if(SUCCEEDED(hr))
			{
				NLM_CONNECTIVITY nlmConnectivity = NLM_CONNECTIVITY::NLM_CONNECTIVITY_DISCONNECTED;
				VARIANT_BOOL isConnected = VARIANT_FALSE;
				hr = pNetworkListManager->get_IsConnectedToInternet(&isConnected);
				if(SUCCEEDED(hr))
				{
					if(isConnected == VARIANT_TRUE)
						connectedStatus = INTERNET_STATUS::CONNECTED;
					else
						connectedStatus = INTERNET_STATUS::DISCONNECTED;
				}

				if(isConnected == VARIANT_FALSE && SUCCEEDED(pNetworkListManager->GetConnectivity(&nlmConnectivity)))
				{
					if(nlmConnectivity & (NLM_CONNECTIVITY_IPV4_LOCALNETWORK | NLM_CONNECTIVITY_IPV4_SUBNET | NLM_CONNECTIVITY_IPV6_LOCALNETWORK | NLM_CONNECTIVITY_IPV6_SUBNET))
					{
						connectedStatus = INTERNET_STATUS::CONNECTED_TO_LOCAL;
					}
				}

				pNetworkListManager->Release();
			}
		}

		CoUninitialize();
	}
	catch(...)
	{
		connectedStatus = INTERNET_STATUS::CONNECTION_ERROR;
	}

	return connectedStatus;
}


BOOL util::pwr_shutdown()
{	
	return ExitWindowsEx(EWX_POWEROFF | EWX_FORCE, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED);
}


BOOL util::pwr_enable_shutdown_privilege()
{
	HANDLE hToken;
	TOKEN_PRIVILEGES tkp;
	if(OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
	{
		LookupPrivilegeValue(NULL, SE_SHUTDOWN_NAME, &tkp.Privileges[0].Luid);
		tkp.PrivilegeCount = 1;
		tkp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		auto res {AdjustTokenPrivileges(hToken, FALSE, &tkp, 0, NULL, 0)};
		if(res) res = GetLastError() == ERROR_SUCCESS;
		CloseHandle(hToken);
		return res;
	}
	return FALSE;
}


BOOL util::pwr_sleep()
{
	return SetSuspendState(0, 0, 0);
}


BOOL util::pwr_hibernate()
{
	return SetSuspendState(1, 0, 0);
}


bool util::pwr_can_hibernate()
{
	SYSTEM_POWER_CAPABILITIES spc {};
	auto status {CallNtPowerInformation(SystemPowerCapabilities, nullptr, 0, &spc, sizeof(spc))};
	if(NT_SUCCESS(status))
		return spc.SystemS4 && spc.HiberFilePresent;
	return false;
}


fs::path util::to_relative_path(const fs::path &abs)
{
	auto path {fs::relative(abs)};
	const auto path_string {path.string()};
	if(path_string.starts_with("..\\") || path_string.empty())
		return abs;
	else if(path_string == ".")
		return ".\\";
	return ".\\" / path;
}


fs::path util::appdir()
{
	std::wstring modpath(4096, '\0');
	modpath.resize(GetModuleFileNameW(0, &modpath.front(), modpath.size()));
	modpath.erase(modpath.rfind('\\'));
	return modpath;
}


fs::path util::app_path()
{
	std::wstring modpath(4096, '\0');
	modpath.resize(GetModuleFileNameW(0, &modpath.front(), modpath.size()));
	return modpath;
}


bool util::is_file_in_sys_path(const std::wstring &fname)
{
	std::wstringstream ss {util::get_sys_var(L"PATH")};
	std::wstring path;
	while(std::getline(ss, path, L';'))
	{
		std::error_code ec;
		if(fs::exists(fs::path {path} / fname, ec))
			return true;
	}
	return false;
}


std::wstring util::get_sys_var(const std::wstring &name)
{
	std::wstring var (32767, ' ');
	var.resize(GetEnvironmentVariable(name.data(), &var.front(), var.size()));
	var.shrink_to_fit();
	return var;
}
