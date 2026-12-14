#pragma once
#include <esp_http_server.h>
#include "handler_registry.h"

#include <esp_err.h>


namespace finance_api {

void RegisterHandlers(HandlerRegistry& registry);

}  // namespace finance_api
