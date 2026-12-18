/*
 * Explorer resource definitions
 *
 * Copyright 2011 Jay Yang
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_EXPLORER_RESOURCE_H
#define __WINE_EXPLORER_RESOURCE_H

#define IDS_EXPLORER_TITLE 1
#define IDS_PATHBOX_LABEL 2
#define IDS_START_LABEL 3
#define IDS_RUN 4
#define IDS_EXIT_LABEL 5
#define IDS_EXIT_PROMPT 6
#define IDS_DESKTOP_TITLE 7
#define IDS_TASKBAR_SETTINGS_MENU 8
#define IDS_TASKBAR_SETTINGS_TITLE 9
#define IDS_FILE_EXPLORER_LABEL 10
#define IDS_SEARCH_HINT 11

/* taskbar context-menu commands (taskbar.c) */
#define ID_TASKBAR_SETTINGS_CMD   2001
#define ID_TB_SETTINGS            ID_TASKBAR_SETTINGS_CMD
#define ID_TB_AUTOHIDE            2002
#define ID_TB_TITLES              2003
#define ID_TB_ALWAYSTOP           2004
#define ID_TB_SHOWDESK            2005
#define ID_TB_TASKMGR             2006
#define ID_TB_CLOCKSET            2007
#define ID_TB_EDITLAYOUT          2008
#define ID_TB_EDIT_DONE           2009
#define ID_TB_EL_RESET            2014
#define ID_TB_EL_RESET_ALL        2015
#define ID_TB_EL_TOGGLE           2016
#define ID_SP_EDITLAYOUT          2017
/* keep in the same order as the TB_EDGE_* enum: bottom, top, left, right */
#define ID_TB_POS_BOTTOM          2010
#define ID_TB_POS_TOP             2011
#define ID_TB_POS_LEFT            2012
#define ID_TB_POS_RIGHT           2013
#define ID_START_EXPLORER         2020
#define ID_START_CONTROL          2021
#define ID_APP_RESTORE            2100
#define ID_APP_MINIMIZE           2101
#define ID_APP_MAXIMIZE           2102
#define ID_APP_CLOSE              2103
#define ID_APP_PIN                2104
#define ID_PIN_OPEN               2110
#define ID_PIN_UNPIN              2111
#define ID_PIN_EARLIER            2118
#define ID_PIN_LATER              2119

/* start panel context-menu commands (startpanel.c) */
#define ID_SP_OPEN                2200
#define ID_SP_PIN_START           2201
#define ID_SP_PIN_TASKBAR         2202
#define ID_SP_UNPIN_START         2203
#define ID_SP_TILE_MEDIUM         2204
#define ID_SP_TILE_WIDE           2205
#define ID_SP_MOVE_EARLIER        2206
#define ID_SP_MOVE_LATER          2207
#define ID_SP_SHUTDOWN            2208
#define ID_SP_SETTINGS            2209
#define ID_SP_CHANGE_ICON         2210
#define ID_SP_RESET_ICON          2211
#define ID_SP_ADD_APP_LIST        2212
#define ID_SP_ADD_APP_TILE        2213
#define ID_SP_ADD_APP_DESK        2214
#define ID_SP_ADD_APP_PIN         2215
#define ID_SHARED_ICON            2450
#define ID_SHARED_ICON_RESET      2451
#define ID_SHARED_ADD_APP         2452
#define ID_SP_SHUFFLE             2300
#define ID_SP_SIZE_BASE           2300    /* + shape * 10 + level */
#define ID_SP_RANDCOLOR           2340
#define ID_SP_CHOOSECOLOR         2341
#define ID_SP_AUTOCOLOR           2342

#endif
