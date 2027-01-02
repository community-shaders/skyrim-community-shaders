// Hides the user's name, which is part of the profile's path and often of the Documents folder's.

#include "Session.h"

#include <algorithm>
#include <format>
#include <string_view>

#include <Windows.h>

#include <ShlObj_core.h>

namespace Diagnostics::Capture
{
	namespace
	{
		std::string Narrow(const std::wstring& a_text, UINT a_codePage)
		{
			const int length = static_cast<int>(a_text.size());
			const int size = WideCharToMultiByte(a_codePage, 0, a_text.data(), length, nullptr, 0, nullptr, nullptr);
			std::string out(static_cast<std::size_t>(std::max(size, 0)), '\0');
			WideCharToMultiByte(a_codePage, 0, a_text.data(), length, out.data(), size, nullptr, nullptr);
			return out;
		}

		std::string Bytes(const std::wstring& a_text) { return { reinterpret_cast<const char*>(a_text.data()), a_text.size() * sizeof(wchar_t) }; }

		/** @brief Everything but ASCII as JSON's \uXXXX. */
		std::string JsonEscaped(const std::wstring& a_text)
		{
			std::string out;
			for (const wchar_t c : a_text)
				if (c < 0x80)
					out += static_cast<char>(c);
				else
					out += std::format("\\u{:04x}", static_cast<unsigned>(c));
			return out;
		}

		std::wstring WithSeparator(const std::wstring& a_path, std::wstring_view a_separator)
		{
			std::wstring out;
			for (const wchar_t c : a_path)
				if (c == L'\\' || c == L'/')
					out += a_separator;
				else
					out += c;
			return out;
		}

		std::wstring ShortForm(const std::wstring& a_path)
		{
			std::wstring out(GetShortPathNameW(a_path.c_str(), nullptr, 0), L'\0');
			out.resize(out.empty() ? 0 : GetShortPathNameW(a_path.c_str(), out.data(), static_cast<DWORD>(out.size())));
			return out;
		}

		std::wstring Profile()
		{
			std::wstring out(GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0), L'\0');
			out.resize(out.empty() ? 0 : GetEnvironmentVariableW(L"USERPROFILE", out.data(), static_cast<DWORD>(out.size())));
			return out;
		}

		std::wstring Documents()
		{
			PWSTR path = nullptr;
			std::wstring out;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DONT_VERIFY, nullptr, &path)) && path)
				out = path;
			CoTaskMemFree(path);
			return out;
		}

		std::vector<PrivatePath> UsersPaths()
		{
			const auto profile = Profile(), documents = Documents();
			std::vector<PrivatePath> paths;
			// Inside the profile, Documents is covered by it.
			const bool inside = !profile.empty() && documents.size() > profile.size() && _wcsnicmp(documents.c_str(), profile.c_str(), profile.size()) == 0 &&
			                    documents[profile.size()] == L'\\';
			if (!inside)
				paths.push_back({ documents, "%DOCUMENTS%" });
			paths.push_back({ profile, "%USERPROFILE%" });
			// Programs are handed TEMP in the short form when the user name has a space or is long.
			for (std::size_t i = 0, count = paths.size(); i < count; ++i)
				paths.push_back({ ShortForm(paths[i].path), paths[i].name });
			return paths;
		}
	}

	std::string Lower(std::string a_text)
	{
		for (auto& c : a_text)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c + ('a' - 'A'));
		return a_text;
	}

	Redaction::Redaction(const std::vector<PrivatePath>& a_paths)
	{
		const auto add = [&](std::string a_text, std::string a_with) {
			a_text = Lower(std::move(a_text));
			if (!std::ranges::contains(spellings, a_text, &Spelling::text))
				spellings.push_back({ std::move(a_text), std::move(a_with) });
		};
		for (const auto& [path, name] : a_paths) {
			auto trimmed = path;
			while (!trimmed.empty() && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
				trimmed.pop_back();
			// A drive alone names nobody, and is in every path.
			if (!std::filesystem::path(trimmed).has_relative_path())
				continue;
			auto lower = trimmed, upper = trimmed;
			CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
			CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
			const auto wideName = Bytes(std::wstring(name.begin(), name.end()));
			for (const auto& cased : { trimmed, lower, upper })
				// As Windows writes it, in JSON, in JSON inside JSON, with forward slashes, and those as some JSON writers escape them.
				for (const std::wstring_view separator : { L"\\", L"\\\\", L"\\\\\\\\", L"/", L"\\/" }) {
					const auto text = WithSeparator(cased, separator);
					// Windows' narrow functions and path::string() give the code page's bytes, and a console program the console's.
					for (const UINT codePage : { UINT{ CP_UTF8 }, UINT{ CP_ACP }, UINT{ CP_OEMCP } })
						add(Narrow(text, codePage), name);
					add(JsonEscaped(text), name);
					add(Bytes(text), wideName);
				}
		}
	}

	std::string Redaction::operator()(std::string a_text) const
	{
		auto lower = Lower(a_text);
		for (const auto& [text, with] : spellings) {
			auto at = lower.find(text);
			if (at == std::string::npos)
				continue;
			std::string out;
			out.reserve(a_text.size());
			std::size_t from = 0;
			for (; at != std::string::npos; at = lower.find(text, from)) {
				out.append(a_text, from, at - from).append(with);
				from = at + text.size();
			}
			out.append(a_text, from);
			a_text = std::move(out);
			lower = Lower(a_text);
		}
		return a_text;
	}

	std::string Redact(std::string a_text)
	{
		static const Redaction redaction(UsersPaths());
		return redaction(std::move(a_text));
	}
}
