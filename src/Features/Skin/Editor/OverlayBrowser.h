#pragma once

#include "../Runtime/Surfaces.h"
#include "OverlayThumbnails.h"

#include <map>
#include <set>

namespace SkinEditor
{
	struct ResourceBrowser;

	/// Editor-only index of loose overlay filenames. Only visible thumbnails request DDS data.
	struct OverlayBrowser
	{
		struct File
		{
			std::string name;
			std::string path;
			SkinSurfaces::Part part;
		};
		struct Folder
		{
			std::string label;
			std::vector<File> files;
			std::vector<size_t> matches;
		};

		std::map<std::string, Folder> folders;
		std::array<std::string, static_cast<size_t>(SkinSurfaces::Part::Count)> lastDirectory;
		SkinSurfaces::Part target = SkinSurfaces::Part::Other;
		int category = 0;  ///< All (0) or a part in display order.
		std::string search;
		bool browseFolders = false;
		bool indexed = false;
		bool incomplete = false;
		int view = 0;
		int lastDraw = -1;
		std::string original;
		OverlayThumbnails thumbnails;
		bool rebuild = false;

		/// Retain the browsing filter independently of the material being edited.
		void Open(ResourceBrowser& a_browser, SkinSurfaces::Part a_part, const std::string& a_source = {});
		/// Release picker resources after the last frame referencing its ImGui draw commands.
		void Close();
		/// Draw the grouped results inside the DDS resource popup.
		std::optional<std::string> Draw(const std::string& a_directory);

	private:
		struct Location
		{
			std::string firstFolder;
			std::set<std::string> expanded;
			float gridScroll = 0;
			float listScroll = 0;
		};
		std::array<Location, static_cast<size_t>(SkinSurfaces::Part::Count) + 1> locations;

		void Index();
		void Filter();
	};
}
