#pragma once
#include "elm.hpp"
void setupAdapter();
void adapterRx(const gw::Frame &f);
void adapterGap(int bus);
cJSON *adapterStatus();
cJSON *adapterLog(cJSON *body, const char *&err);
bool configureAdapter(cJSON *body, const char *&err);
bool adapterAllowed(unsigned generation);
void physicalQuery(gw::Elm &elm, uint8_t bus, const uint8_t *request, int n, unsigned generation);
