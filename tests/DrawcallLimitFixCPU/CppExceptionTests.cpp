// What an unhandled C++ exception says, read from its exception record as the crash handler's filter does.
#include "Check.h"
#include "Utils/CppException.h"

#include <stdexcept>
#include <string>

namespace
{
	Util::CppException::Text text;
	bool described = false;

	LONG Read(const EXCEPTION_POINTERS* a_exception)
	{
		text = {};
		described = Util::CppException::Describe(*a_exception->ExceptionRecord, text);
		return EXCEPTION_EXECUTE_HANDLER;
	}

	void Run(void (*a_throw)())
	{
		__try {
			a_throw();
		} __except (Read(GetExceptionInformation())) {
		}
	}

	struct Other
	{
		std::string words = "second base";
		virtual ~Other() = default;
	};
	struct Second :
	    Other,
	    std::runtime_error
	{
		Second() :
			std::runtime_error("second base's message") {}
	};
	struct Virtual :
	    virtual std::exception
	{
		const char* what() const noexcept override { return "a virtual base's message"; }
	};
	// The exception is not at the start of the virtual base.
	struct SecondInVirtual :
	    virtual Second
	{
		std::string words = "the whole object";
	};
}

int main()
{
	Run([] { throw std::runtime_error("Out of descriptor heap space"); });
	CHECK(described && std::string(text.what) == "Out of descriptor heap space" && std::string(text.type).find("runtime_error") != std::string::npos);
	Run([] { throw Second(); });
	CHECK(described && std::string(text.what) == "second base's message" && std::string(text.type).find("Second") != std::string::npos);
	Run([] { throw Virtual(); });
	CHECK(described && std::string(text.what) == "a virtual base's message");
	Run([] { throw SecondInVirtual(); });
	CHECK(described && std::string(text.what) == "second base's message");
	Run([] { throw std::runtime_error(std::string(5000, 'x')); });
	CHECK(described && std::string(text.what) == std::string(sizeof(text.what) - 1, 'x'));
	Run([] { throw 5; });
	CHECK(described && !*text.what && std::string(text.type) == ".H");
	Run([] { *static_cast<volatile int*>(nullptr) = 0; });
	CHECK(!described);
}
