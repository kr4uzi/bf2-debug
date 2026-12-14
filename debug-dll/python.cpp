#include "python.h"
#include <stdexcept>
#include <format>
#include <print>
using namespace bf2py;

std::string py_utils::string(PyObject* value, bool repr)
{
	PyErrorScope errors;
	PyNewRef text = repr ? PyObject_Repr(value) : PyObject_Str(value);
	if (text && PyString_Check(text.get()))
		return std::string(PyString_AsString(text), PyString_Size(text));
	return "<unprintable>";
}

struct py_print_wrapper {
	const char* _target;
	PyNewRef _newIO;
	PyNewRef _oldIO;

	py_print_wrapper(const char* target, PyObject* stringIO)
		: _target(target),
		_newIO(PyObject_CallObject(stringIO, nullptr)),
		_oldIO(PyNewRef::borrow(PySys_GetObject(const_cast<char*>(target))))
	{
		if (!_newIO) {
			throw std::runtime_error{ std::format("failed to initialize StringIO for {}", target) };
		}

		if (PySys_SetObject(const_cast<char*>(target), _newIO) == -1) {
			throw std::runtime_error{ std::format("failed to set sys.{} to StringIO", target) };
		}
	}

	~py_print_wrapper()
	{
		if (PySys_SetObject(const_cast<char*>(_target), _oldIO) == -1) {
			std::println(stderr, "failed to restore sys.{}", _target);
		}
	}

	std::u8string str() {
		PyNewRef value = PyObject_CallMethod(_newIO, (char*)"getvalue", nullptr);
		if (value && PyString_Check(value.get())) {
			return {reinterpret_cast<char8_t*>(PyString_AsString(value)), static_cast<std::size_t>(PyString_Size(value))};
		}

		std::println(stderr, "StringIO::getvalue failed for {}", _target);
		return u8"";
	}
};

std::expected<py_call_result, std::u8string> py_utils::call(std::function<PyObject*()> callback)
{
	// BF2 sets sys.path after Py_Initialize. Resolve this optional dependency
	// on demand so a missing StringIO never disables breakpoints.
	PyErrorScope errors;
	PyNewRef module = PyImport_ImportModule((char*)"StringIO");
	PyNewRef pyStringIOClass = module ? PyObject_GetAttrString(module, (char*)"StringIO") : nullptr;
	if (!pyStringIOClass)
		return std::unexpected(u8"StringIO is unavailable");

	try {
		auto pyStdout = py_print_wrapper("stdout", pyStringIOClass);
		auto pyStderr = py_print_wrapper("stderr", pyStringIOClass);
		return py_call_result{
			.result = callback(),
			.out = pyStdout.str(),
			.err = pyStderr.str()
		};
	}
	catch (const std::runtime_error& e) {
		return std::unexpected(reinterpret_cast<const char8_t*>(e.what()));
	}
}

std::string py_utils::dis(PyCodeObject* co, int lasti)
{
	auto result = py_utils::call([&] -> PyObject* {
		PyNewRef disModule = PyImport_ImportModule((char*)"dis");
		if (!disModule)
			return nullptr;
		PyNewRef disFunc = PyObject_GetAttrString(disModule, (char*)"disassemble");
		if (!disFunc)
			return nullptr;
		auto disRes = PyObject_CallFunction(disFunc, (char*)"Oi", co, lasti);
		if (!disRes) {
			PyErr_Print();
		}
		
		return disRes;
	});

	if (!result) {
		return reinterpret_cast<const char*>(result.error().c_str());
	}

	if (!result->err.empty()) {
		return reinterpret_cast<const char*>(result->err.c_str());
	}

	if (!result->out.empty()) {
		return reinterpret_cast<const char*>(result->out.c_str());
	}

	return "Failed to dissassemble bytecode - sys.path might not yet be initialized";
}
