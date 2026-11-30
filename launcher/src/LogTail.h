#pragma once
#include <QString>

// The last `lines` non-empty lines of a log file, for the Play tab's error
// box. Command echo lines ("$ program args...", written by GameBuilder before
// each tool runs) are left out when `skipCommands` is set: they are long and
// say nothing about what went wrong. Reads at most the file's last 256 KiB.
// Empty when the file can't be read.
QString logTail(const QString &path, int lines, bool skipCommands = false);
