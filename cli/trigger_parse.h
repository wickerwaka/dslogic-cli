/*
 * This file is part of the DSView project.
 *
 * Copyright (C) 2024 DSView headless CLI contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef DSL_CLI_TRIGGER_PARSE_H
#define DSL_CLI_TRIGGER_PARSE_H

#include "output.h" /* for CAP_NAME_LEN */

/*
 * Configure a simple (single-stage) hardware trigger from a spec string of the
 * form "ch0=R,SCL=1,5=F". Each clause is KEY=COND where KEY is a channel name
 * (matched first, exactly) or a numeric index (optional "ch" prefix). Channels
 * not named default to don't-care ('X'). `pos_percent` sets the pre-trigger
 * capture position (0-100).
 *
 * `names[i]` gives the effective name of channel i (or "" if unnamed), for
 * i in [0, nchan); pass NULL/0 to disable name resolution.
 *
 * Returns: 1 if at least one active condition was set (trigger enabled),
 *          0 if no active condition (free-running),
 *         -1 on parse error (a message is printed to stderr).
 */
int trigger_parse_simple(const char *spec, int pos_percent,
                         const char (*names)[CAP_NAME_LEN], int nchan);

#endif /* DSL_CLI_TRIGGER_PARSE_H */
