#pragma once

// fast keyword compare for SFM's expression parser, on/off = Opt::fastExprParse
bool InstallExprParseFix();
void RefreshExprParseHook(); // hooked only while it's on
