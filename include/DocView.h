/*
 * DocView.h - MUI custom class that shows any datatype document
 *             (AmigaGuide, text, Markdown, ...) as a live, scrollable view.
 *
 * AmigaOS 4.1 / MUI 5
 *
 * The class is a subclass of MUIC_Area. It creates the datatype object
 * when a file is set, adds it to the window as a BOOPSI gadget while the
 * object is shown, keeps optional MUI scrollbars in sync, forwards
 * keyboard and mouse-wheel input, and exposes navigation (Retrace,
 * Contents, Browse, ...) as methods.
 */

#ifndef DOCVIEW_H
#define DOCVIEW_H

#include <exec/types.h>
#include <utility/tagitem.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <libraries/mui.h>

/*
 * Tag base. Replace with one derived from your own MUI serial number:
 *   TAG_USER | (serial << 16)
 */
#define DOCVIEW_TAGBASE (TAG_USER | 0x00DC0000UL)

/* ---------------------------------------------------------------------
 * Attributes            (I = init, S = set, G = get, N = notifiable)
 * ------------------------------------------------------------------ */

/* ISGN STRPTR  File to load. Setting it (again) (re)loads the document.
                NULL or "" unloads it. The string is copied.             */
#define MUIA_DocView_File          (DOCVIEW_TAGBASE + 0x01)

/* IS.. STRPTR  Node to show. Before a load: start node for the next
                load (DTA_NodeName). While loaded: jumps there (DTM_GOTO).
                In one SetAttrs() with MUIA_DocView_File it applies to
                that file.                                               */
#define MUIA_DocView_Node          (DOCVIEW_TAGBASE + 0x02)

/* I... ULONG   Only accept datatypes of this group (GID_TEXT,
                GID_DOCUMENT, ...). 0 = accept anything (default).       */
#define MUIA_DocView_GroupID       (DOCVIEW_TAGBASE + 0x03)

/* I... Object* MUI Scrollbar/Prop objects to keep in sync (optional).
                They must live in the same window as the DocView.        */
#define MUIA_DocView_VScroller     (DOCVIEW_TAGBASE + 0x04)
#define MUIA_DocView_HScroller     (DOCVIEW_TAGBASE + 0x05)

/* ..GN STRPTR  Title of the document / current node. Never NULL.        */
#define MUIA_DocView_Title         (DOCVIEW_TAGBASE + 0x10)

/* ..GN BOOL    The datatype is busy (laying out, loading a node).       */
#define MUIA_DocView_Busy          (DOCVIEW_TAGBASE + 0x11)

/* ..GN BOOL    A document is loaded.                                    */
#define MUIA_DocView_Loaded        (DOCVIEW_TAGBASE + 0x12)

/* ..GN ULONG   Bit mask of the trigger methods the datatype offers,
                one bit per STM_xxx value; test with DOCVIEW_TRIGGER_BIT. */
#define MUIA_DocView_TriggerMask   (DOCVIEW_TAGBASE + 0x13)

/* ..G. struct DTMethod *  The datatype's DTA_TriggerMethods list
                (labels for building a toolbar). Valid while loaded.     */
#define MUIA_DocView_Triggers      (DOCVIEW_TAGBASE + 0x14)

/* ..G. STRPTR  Datatype name, base name and group name. Never NULL.     */
#define MUIA_DocView_DataTypeName  (DOCVIEW_TAGBASE + 0x15)
#define MUIA_DocView_BaseName      (DOCVIEW_TAGBASE + 0x16)
#define MUIA_DocView_GroupName     (DOCVIEW_TAGBASE + 0x17)

/* ..GN STRPTR  Text of the last error ("" if none). Never NULL.         */
#define MUIA_DocView_ErrorText     (DOCVIEW_TAGBASE + 0x18)

/* ..G. Object* The datatype object itself, for advanced use. Do not
                dispose of it or add/remove it yourself.                 */
#define MUIA_DocView_Object        (DOCVIEW_TAGBASE + 0x19)

/* .SGN LONG    Scroll position, in the datatype's units (lines for text). */
#define MUIA_DocView_TopVert       (DOCVIEW_TAGBASE + 0x20)
#define MUIA_DocView_TopHoriz      (DOCVIEW_TAGBASE + 0x21)

/* ..G. LONG    Document size and visible size, in the same units.       */
#define MUIA_DocView_TotalVert     (DOCVIEW_TAGBASE + 0x22)
#define MUIA_DocView_TotalHoriz    (DOCVIEW_TAGBASE + 0x23)
#define MUIA_DocView_VisibleVert   (DOCVIEW_TAGBASE + 0x24)
#define MUIA_DocView_VisibleHoriz  (DOCVIEW_TAGBASE + 0x25)

/* ---------------------------------------------------------------------
 * Methods
 * ------------------------------------------------------------------ */

/* Fire a trigger method (STM_RETRACE, STM_CONTENTS, ...).
   Returns the datatype's result, FALSE if not shown/loaded.             */
#define MUIM_DocView_Trigger       (DOCVIEW_TAGBASE + 0x40)
struct MUIP_DocView_Trigger  { ULONG MethodID; ULONG Function; };

/* Jump to a named node (DTM_GOTO). FALSE if unsupported or not shown.   */
#define MUIM_DocView_Goto          (DOCVIEW_TAGBASE + 0x41)
struct MUIP_DocView_Goto     { ULONG MethodID; STRPTR Node; };

/* Reload the current file. Returns TRUE on success.                     */
#define MUIM_DocView_Reload        (DOCVIEW_TAGBASE + 0x42)

/* Copy to the clipboard (DTM_COPY): the selection or the whole
   document, depending on the datatype.                                  */
#define MUIM_DocView_Copy          (DOCVIEW_TAGBASE + 0x43)

/* Write the document in raw form (DTM_WRITE, DTWM_RAW) to a file.
   For text-based datatypes this is usually plain text.                  */
#define MUIM_DocView_SaveRaw       (DOCVIEW_TAGBASE + 0x44)
struct MUIP_DocView_SaveRaw  { ULONG MethodID; STRPTR File; };

/* TRUE if the loaded datatype supports a DTM_xxx method.                */
#define MUIM_DocView_Supports      (DOCVIEW_TAGBASE + 0x45)
struct MUIP_DocView_Supports { ULONG MethodID; ULONG DTMethod; };

/* ---------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------ */

#define DOCVIEW_TRIGGER_BIT(stm) ((ULONG)(stm) < 32 ? (1UL << (stm)) : 0UL)

extern struct MUI_CustomClass *DocViewClass;

/* Call once after opening muimaster.library and datatypes.library.     */
struct MUI_CustomClass *DocView_Create(void);

/* Call after the application has been disposed.                         */
void DocView_Delete(void);

/* Object macro, used like MUI's own: DocViewObject, ..., End
   Like MUI's macros it needs __USE_INLINE__ in the file that uses it.   */
#define DocViewObject NewObject(DocViewClass->mcc_Class, NULL

#endif /* DOCVIEW_H */
