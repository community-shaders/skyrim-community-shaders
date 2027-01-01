#pragma once

#include <cstdint>
#include <source_location>
#include <string_view>

/**
* @brief The boundary check. What a recording binds may change only at the adoption point, inside Frame::Driver::OnBegin. On the render
* owner outside it, versions adopted and graphs attached (TapError::OutsideAdoption), and client registrations and structural build
* requests (TapError::LateChange) are tap errors. A new resource's first version is no error.
*/
namespace RenderGraph::Frame::Boundary
{
	/** @brief Whether this thread is inside the adoption point. */
	bool InAdoptionPoint();

	/** @brief Marks the adoption point on this thread. */
	class Scope
	{
	public:
		Scope();
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		bool outer;
	};

	/** @brief Names who adopts versions or attaches builds on this thread while it lives. a_tag must outlive it. */
	class Caller
	{
	public:
		explicit Caller(std::string_view a_tag);
		~Caller();
		Caller(const Caller&) = delete;
		Caller& operator=(const Caller&) = delete;

	private:
		std::string_view outer;
	};

	/** @brief Sets ORG's adoption observer. */
	void Install();

	/** @brief A registration or structural build request. Changes made while it lives are part of it and not reported again. */
	class Change
	{
	public:
		Change(std::string_view a_what, std::string_view a_caller, const std::source_location& a_where = std::source_location::current());
		~Change();
		Change(const Change&) = delete;
		Change& operator=(const Change&) = delete;
	};

	/** @brief A graph was attached for a_epoch. */
	void NoteAttach(std::string_view a_epoch);
}
