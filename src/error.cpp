#include <stdio.h>
#include <stdarg.h>

#include "rwbase.h"
#include "rwerror.h"

namespace rw {

static Error error;

void
setError(Error *e)
{
	error = *e;
}

Error*
getError(Error *e)
{
	*e = error;
	error.plugin = 0;
	error.code = 0;
	return e;
}

#define ECODE(c, s) s

const char *errstrs[] = {
	"No error",
#include "base.err"
};

#undef ECODE

char*
dbgsprint(uint32 code, ...)
{
	va_list ap;
	static char strbuf[512];

	if(code & 0x80000000)
		code &= ~0x80000000;
	if(code >= nelem(errstrs)){
		snprintf(strbuf, sizeof(strbuf), "Unknown error %u", code);
		return strbuf;
	}
	va_start(ap, code);
	vsnprintf(strbuf, sizeof(strbuf), errstrs[code], ap);
	va_end(ap);
	return strbuf;
}

}
