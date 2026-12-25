#ifndef ANGELSCRIPT_LSP_IMPLICIT_CONVERSION_OBSERVER_H
#define ANGELSCRIPT_LSP_IMPLICIT_CONVERSION_OBSERVER_H

#include "as_config.h"

#include <cstddef>

#include "angelscript.h"

BEGIN_AS_NAMESPACE

struct asSImplicitConversionFacts
{
	const char *section = nullptr;
	size_t offset = 0;
	const asITypeInfo *sourceObjectType = nullptr;
	const asITypeInfo *targetObjectType = nullptr;
	bool sourceIsConstant = false;
	bool sourceIsVariable = false;
	bool sourceObjectIsConst = false;
	bool sourceIsMathType = false;
	bool sourceIsIntegerType = false;
	bool sourceIsUnsignedType = false;
	bool sourceIsFloatType = false;
	bool sourceIsDoubleType = false;
	int sourceSizeInBytes = 0;
	bool targetIsMathType = false;
	bool targetIsIntegerType = false;
	bool targetIsUnsignedType = false;
	bool targetIsFloatType = false;
	bool targetIsDoubleType = false;
	int targetSizeInBytes = 0;
};

using asFImplicitConversionFilter = bool (*)(void *, const asSImplicitConversionFacts &);
using asFImplicitConversionObserver = void (*)(void *, const asSImplicitConversionFacts &,
												 const char *, const char *);

struct asSImplicitConversionObserver
{
	asFImplicitConversionFilter filter;
	asFImplicitConversionObserver callback;
	void *userData;
};

inline thread_local asSImplicitConversionObserver *asGImplicitConversionObserver = nullptr;

inline bool asShouldRecordImplicitConversion(const asSImplicitConversionFacts &facts)
{
	return asGImplicitConversionObserver && asGImplicitConversionObserver->filter &&
		asGImplicitConversionObserver->filter(asGImplicitConversionObserver->userData, facts);
}

inline void asRecordImplicitConversion(const asSImplicitConversionFacts &facts,
										   const char *sourceType, const char *targetType)
{
	if (asGImplicitConversionObserver && asGImplicitConversionObserver->callback)
		asGImplicitConversionObserver->callback(asGImplicitConversionObserver->userData, facts, sourceType, targetType);
}

class asCScopedImplicitConversionObserver
{
public:
	explicit asCScopedImplicitConversionObserver(asSImplicitConversionObserver *observer)
		: previous(asGImplicitConversionObserver)
	{
		asGImplicitConversionObserver = observer;
	}

	~asCScopedImplicitConversionObserver()
	{
		asGImplicitConversionObserver = previous;
	}

	asCScopedImplicitConversionObserver(const asCScopedImplicitConversionObserver &) = delete;
	asCScopedImplicitConversionObserver &operator=(const asCScopedImplicitConversionObserver &) = delete;

private:
	asSImplicitConversionObserver *previous;
};

END_AS_NAMESPACE

#endif