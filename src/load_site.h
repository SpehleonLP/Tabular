#ifndef TABULAR_LOAD_SITE_H
#define TABULAR_LOAD_SITE_H

// Where a reader or a check stands in the caller's load_record, and the three ways it records what
// it finds there. Not a public header.

#include "Support/load_record.h"
#include "Support/strings.h"

#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace tabular::detail
{

// Where a reader stands: the record it fills, and the path its entries start with, which is
// the bracket as the file wrote it ("table t", "machine m") and then what the reader is inside
// (a column, an input, a clause).
class site
{
public:
	site(load_record& record, std::string section) : _record(&record), _path{std::move(section)} {}

	site Under(std::string segment) const
	{
		site inner = *this;
		inner._path.push_back(std::move(segment));
		return inner;
	}

	load_record&                 record() const { return *_record; }
	std::span<std::string const> path() const { return _path; }

	// How many entries the record holds: a reader that read a section compares it before and
	// after to learn whether the section was refused.
	size_t Count() const { return _record->reading.size() + _record->validation.size(); }

private:
	load_record*             _record;
	std::vector<std::string> _path;
};

// Records an Error whose text is the message, in record.reading (the bytes are not a document:
// a bracket, an s-expression, a header cell, a command list) or, from Refuse, in
// record.validation (the document does not fit: a declaration, a name, a table or machine).
// Both answer nothing, for a reader that returns an optional; Fail answers false.
template<typename... Args>
std::nullopt_t Unreadable(site const& at, uint32_t line, Args const&... message)
{
	PushEntry(at.record().reading, load_severity::Error, at.path(), int(line), 0, cc(std::string(), message...));
	return std::nullopt;
}

template<typename... Args>
std::nullopt_t Refuse(site const& at, uint32_t line, Args const&... message)
{
	PushEntry(at.record().validation, load_severity::Error, at.path(), int(line), 0, cc(std::string(), message...));
	return std::nullopt;
}

template<typename... Args>
bool Fail(site const& at, uint32_t line, Args const&... message)
{
	Refuse(at, line, message...);
	return false;
}

}

#endif // TABULAR_LOAD_SITE_H
