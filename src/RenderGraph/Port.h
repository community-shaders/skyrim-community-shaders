#pragma once

#include "RenderGraph/Fatal.h"

#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace org
{
	class GraphHost;
}

namespace RenderGraph
{
	/**
	 * @brief The skeleton every feature port shares. A port derives from Port<T>, names itself in `static constexpr std::string_view kName`,
	 * keeps its state in `std::unique_ptr<Impl> impl` (null until Setup succeeds), and declares `friend class RenderGraph::Port<T>;`.
	 */
	template <class T>
	class Port
	{
	public:
		static T& Get()
		{
			static T s_port;
			return s_port;
		}

		/** @brief Every setup failure is fatal, so this is false only before setup. */
		bool IsActive() const { return static_cast<const T&>(*this).impl != nullptr; }

	protected:
		Port() = default;

		/** @brief Setup's prologue: null once set up, so Setup returns, else the graph's host. */
		org::GraphHost* BeginSetup() const { return !IsActive() ? SetupHost() : nullptr; }

		/** @brief For a setup that makes the port again. Fatal when the graph does not run. */
		static org::GraphHost* SetupHost() { return &RequireGraphHost(T::kName); }

		[[noreturn]] static void Fatal(std::string_view a_why) { RenderGraph::Fatal(T::kName, a_why); }
	};
}
