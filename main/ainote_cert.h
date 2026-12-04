#pragma once

#if __has_include("ainote_cert_local.h")
#include "ainote_cert_local.h"
#else
#define AINOTE_SERVER_CERT_PEM ((const char *)0)
#endif
