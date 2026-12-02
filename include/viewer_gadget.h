/*

************************************************************
**
** Created by: codebench 0.55 (19.10.2017)
**
** Project: AmiMarkdown
**
** File: viewer_gadget.h
**
** Date: 04-01-2021 11:50:48
**
************************************************************

*/


#ifndef MD_VIEWER_GADGET_H
#define MD_VIEWER_GADGET_H

#include <libraries/mui.h>

#include <mui/HTMLview_mcc.h>

#include "keyfile_tagbase.h"


#define MV_Dummy (TAGBASE_BILLY | 0x00000800)


/*************************/
/******** METHODS ********/
/*************************/

/* Internal: called by a timer to restore the scroll position after a page reload */
#define MVM_MDViewer_RestoreScroll (MV_Dummy + 1)



struct MUI_CustomClass *InitMarkdownViewerClass (void);


void FreeMarkdownViewerClass (struct MUI_CustomClass *mui_class_p);

uint32 LoadHtmlImage (struct Hook *hook_p, Object *obj_p, struct HTMLview_LoadMsg *lmsg);


/**
 * Set the Markdown file whose directory is used to resolve relative image paths
 * in the internal viewer.
 *
 * @param markdown_filename_s The Markdown file being viewed or NULL to clear it.
 */
void SetViewerImageDirectory (CONST_STRPTR markdown_filename_s);
 
#endif
