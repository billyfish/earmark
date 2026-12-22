/*
 * DocView.c - MUI custom class that shows any datatype document
 *             (AmigaGuide, text, Markdown, ...) as a live, scrollable view.
 *
 * AmigaOS 4.1 / MUI 5. See DocView.h for the public interface.
 *
 * How it works
 *  - The datatype object is created when MUIA_DocView_File is set and
 *    lives until the file changes or the DocView is disposed, so it
 *    survives the window being closed and reopened.
 *  - While the DocView is shown (MUIM_Show .. MUIM_Hide) the object is
 *    added to the window as a gadget with AddDTObject(). MUI calls
 *    Hide/Show around every relayout, so position and size stay right.
 *  - The datatype reports changes via IDCMP_IDCMPUPDATE (ICA_TARGET is
 *    ICTARGET_IDCMP). A MUI event handler catches them: DTA_Sync means
 *    the background layout has finished; DTA_Title, DTA_Busy and the
 *    scroll attributes are turned into notifiable MUI attributes.
 *
 * This file uses explicit interface calls (IExec->..., IDataTypes->...),
 * so it must NOT be compiled with __USE_INLINE__.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <devices/inputevent.h>
#include <intuition/intuition.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <intuition/icclass.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <libraries/mui.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/utility.h>
#include <proto/datatypes.h>
#include <proto/muimaster.h>

#include <string.h>

#include "DocView.h"

struct MUI_CustomClass *DocViewClass = NULL;

/* Raw key codes (see devices/rawkeycodes.h on OS4) */
#define DV_KEY_SPACE     0x40
#define DV_KEY_BACKSPACE 0x41
#define DV_KEY_TAB       0x42
#define DV_KEY_ENTER     0x43
#define DV_KEY_RETURN    0x44
#define DV_KEY_PAGEUP    0x48
#define DV_KEY_PAGEDOWN  0x49
#define DV_KEY_UP        0x4C
#define DV_KEY_DOWN      0x4D
#define DV_KEY_RIGHT     0x4E
#define DV_KEY_LEFT      0x4F
#define DV_KEY_HOME      0x70
#define DV_KEY_END       0x71

#define DV_WHEEL_LINES   3

#ifdef IDCMP_EXTENDEDMOUSE
#define DV_IDCMP (IDCMP_IDCMPUPDATE | IDCMP_RAWKEY | IDCMP_EXTENDEDMOUSE)
#else
#define DV_IDCMP (IDCMP_IDCMPUPDATE | IDCMP_RAWKEY)
#endif

struct DocViewData
{
    Object          *dto;           /* the datatype object                */
    STRPTR           file;          /* copy of the file name              */
    STRPTR           node;          /* pending start node                 */
    ULONG            groupID;       /* 0 = any                            */
    Object          *vscroll;
    Object          *hscroll;

    struct MUI_EventHandlerNode ehn;
    BOOL             ehnAdded;
    BOOL             shown;         /* between MUIM_Show and MUIM_Hide    */
    BOOL             added;         /* dto is in the window's gadget list */
    BOOL             busy;
    UWORD            gadID;

    ULONG            triggerMask;
    struct DTMethod *triggers;

    int32            topV, visV, totV;
    int32            topH, visH, totH;

    TEXT             title[256];
    TEXT             dtName[64];
    TEXT             baseName[64];
    TEXT             groupName[64];
    TEXT             errorText[160];
};

static UWORD nextGadID = 0xD0C0;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static STRPTR DupStr(CONST_STRPTR s)
{
    STRPTR copy;
    uint32 len;

    if (s == NULL || *s == '\0')
        return NULL;

    len  = strlen(s) + 1;
    copy = IExec->AllocVecTags(len, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

static void FreeStr(STRPTR *s)
{
    if (*s)
    {
        IExec->FreeVec(*s);
        *s = NULL;
    }
}

static void CopyStr(TEXT *dst, CONST_STRPTR src, uint32 size)
{
    if (src)
    {
        strncpy(dst, src, size - 1);
        dst[size - 1] = '\0';
    }
    else
        dst[0] = '\0';
}

/* Set a read-only attribute on the superclass so MUI fires notifications */
static void DV_Notify(Class *cl, Object *obj, Tag tag, uint32 value)
{
    IIntuition->ISetSuperAttrs(cl, obj, tag, value, TAG_DONE);
}

static BOOL DV_Inside(Object *obj, int32 x, int32 y)
{
    return (BOOL)(x >= _mleft(obj) && x <= _mright(obj) &&
                  y >= _mtop(obj)  && y <= _mbottom(obj));
}

static int32 DV_Clamp(int32 v, int32 total, int32 visible)
{
    int32 max = total - visible;

    if (max < 0) max = 0;
    if (v > max) v = max;
    if (v < 0)   v = 0;
    return v;
}

static BOOL DV_Supports(struct DocViewData *d, uint32 methodID)
{
    uint32 *methods;

    if (d->dto == NULL)
        return FALSE;

    methods = IDataTypes->GetDTMethods(d->dto);
    return (BOOL)(methods && IDataTypes->FindMethod(methods, methodID) != NULL);
}

/* ------------------------------------------------------------------ */
/* State updates                                                       */
/* ------------------------------------------------------------------ */

static void DV_SetError(Class *cl, Object *obj, struct DocViewData *d, int32 err)
{
    if (err == 0)
        d->errorText[0] = '\0';
    else if (err >= DTERROR_UNKNOWN_DATATYPE)
        CopyStr(d->errorText, IDataTypes->GetDTString(err), sizeof(d->errorText));
    else if (!IDOS->Fault(err, NULL, d->errorText, sizeof(d->errorText)))
        CopyStr(d->errorText, "Unknown error", sizeof(d->errorText));

    DV_Notify(cl, obj, MUIA_DocView_ErrorText, (uint32)d->errorText);
}

/* Read the scroll state from the datatype, update scrollbars, notify */
static void DV_SyncScroll(Class *cl, Object *obj, struct DocViewData *d)
{
    uint32 topV = 0, visV = 0, totV = 0;
    uint32 topH = 0, visH = 0, totH = 0;

    if (d->dto)
    {
        IDataTypes->GetDTAttrs(d->dto,
            DTA_TopVert,      &topV,
            DTA_VisibleVert,  &visV,
            DTA_TotalVert,    &totV,
            DTA_TopHoriz,     &topH,
            DTA_VisibleHoriz, &visH,
            DTA_TotalHoriz,   &totH,
            TAG_DONE);
    }

    if (d->vscroll)
    {
        IIntuition->SetAttrs(d->vscroll,
            MUIA_NoNotify,     TRUE,
            MUIA_Prop_Entries, totV,
            MUIA_Prop_Visible, visV,
            MUIA_Prop_First,   topV,
            TAG_DONE);
    }

    if (d->hscroll)
    {
        IIntuition->SetAttrs(d->hscroll,
            MUIA_NoNotify,     TRUE,
            MUIA_Prop_Entries, totH,
            MUIA_Prop_Visible, visH,
            MUIA_Prop_First,   topH,
            TAG_DONE);
    }

    d->visV = (int32)visV;  d->totV = (int32)totV;
    d->visH = (int32)visH;  d->totH = (int32)totH;

    if ((int32)topV != d->topV)
    {
        d->topV = (int32)topV;
        DV_Notify(cl, obj, MUIA_DocView_TopVert, topV);
    }
    if ((int32)topH != d->topH)
    {
        d->topH = (int32)topH;
        DV_Notify(cl, obj, MUIA_DocView_TopHoriz, topH);
    }
}

static void DV_UpdateTriggers(Class *cl, Object *obj, struct DocViewData *d)
{
    struct DTMethod *tm = NULL, *m;
    ULONG mask = 0;

    if (d->dto)
        IDataTypes->GetDTAttrs(d->dto, DTA_TriggerMethods, &tm, TAG_DONE);

    for (m = tm; m && m->dtm_Label; m++)
        mask |= DOCVIEW_TRIGGER_BIT(m->dtm_Method);

    d->triggers = tm;

    if (mask != d->triggerMask)
    {
        d->triggerMask = mask;
        DV_Notify(cl, obj, MUIA_DocView_TriggerMask, mask);
    }
}

/* Names and initial title, after a (re)load */
static void DV_UpdateInfo(Class *cl, Object *obj, struct DocViewData *d)
{
    struct DataType *dtn = NULL;
    CONST_STRPTR title = NULL;

    d->dtName[0] = d->baseName[0] = d->groupName[0] = '\0';

    if (d->dto)
    {
        IDataTypes->GetDTAttrs(d->dto,
            DTA_DataType, &dtn,
            DTA_Title,    &title,
            TAG_DONE);

        if (dtn && dtn->dtn_Header)
        {
            CopyStr(d->dtName,   dtn->dtn_Header->dth_Name,     sizeof(d->dtName));
            CopyStr(d->baseName, dtn->dtn_Header->dth_BaseName, sizeof(d->baseName));
            CopyStr(d->groupName,
                    IDataTypes->GetDTString(dtn->dtn_Header->dth_GroupID),
                    sizeof(d->groupName));
        }

        if ((title == NULL || *title == '\0') && d->file)
            title = IDOS->FilePart(d->file);
    }

    CopyStr(d->title, title, sizeof(d->title));
    DV_Notify(cl, obj, MUIA_DocView_Title, (uint32)d->title);

    DV_UpdateTriggers(cl, obj, d);
}

/* ------------------------------------------------------------------ */
/* Adding / removing the datatype gadget                               */
/* ------------------------------------------------------------------ */

static void DV_Attach(Object *obj, struct DocViewData *d)
{
    if (d->dto == NULL || !d->shown || d->added)
        return;

    IDataTypes->SetDTAttrs(d->dto, NULL, NULL,
        GA_Left,   _mleft(obj),
        GA_Top,    _mtop(obj),
        GA_Width,  _mwidth(obj),
        GA_Height, _mheight(obj),
        TAG_DONE);

    IDataTypes->AddDTObject(_window(obj), NULL, d->dto, -1);
    d->added = TRUE;

    IDataTypes->RefreshDTObjects(d->dto, _window(obj), NULL, TAG_DONE);
}

static void DV_Detach(Object *obj, struct DocViewData *d)
{
    if (d->added)
    {
        /* waits for a running background layout to finish */
        IDataTypes->RemoveDTObject(_window(obj), d->dto);
        d->added = FALSE;
    }
}

static void DV_DisposeDoc(Object *obj, struct DocViewData *d)
{
    if (d->dto)
    {
        DV_Detach(obj, d);
        IDataTypes->DisposeDTObject(d->dto);
        d->dto = NULL;
    }

    d->triggers = NULL;
    d->busy     = FALSE;
    d->topV = d->visV = d->totV = 0;
    d->topH = d->visH = d->totH = 0;
}

static BOOL DV_Load(Class *cl, Object *obj, struct DocViewData *d, CONST_STRPTR file)
{
    int32 err = 0;

    if (file != d->file)            /* not a reload of the same buffer */
    {
        STRPTR copy = DupStr(file);
        FreeStr(&d->file);
        d->file = copy;
    }

    DV_DisposeDoc(obj, d);

    if (d->file)
    {
        d->dto = IDataTypes->NewDTObject(d->file,
            d->groupID ? DTA_GroupID  : TAG_IGNORE, d->groupID,
            d->node    ? DTA_NodeName : TAG_IGNORE, (uint32)d->node,
            GA_ID,      d->gadID,
            ICA_TARGET, ICTARGET_IDCMP,
            TAG_DONE);

        if (d->dto == NULL)
            err = IDOS->IoErr();

        FreeStr(&d->node);          /* a start node is used once */
    }

    DV_UpdateInfo(cl, obj, d);
    DV_SetError(cl, obj, d, err);
    DV_SyncScroll(cl, obj, d);
    DV_Notify(cl, obj, MUIA_DocView_Busy, FALSE);
    DV_Notify(cl, obj, MUIA_DocView_Loaded, d->dto != NULL);

    if (d->shown)
    {
        /* clear the old contents, then put the new gadget in place */
        IMUIMaster->MUI_Redraw(obj, MADF_DRAWOBJECT);
        DV_Attach(obj, d);
    }

    return (BOOL)(d->dto != NULL);
}

/* ------------------------------------------------------------------ */
/* Navigation                                                          */
/* ------------------------------------------------------------------ */

static void DV_ScrollTo(Class *cl, Object *obj, struct DocViewData *d,
                        BOOL doV, int32 v, BOOL doH, int32 h)
{
    if (d->dto == NULL || !d->added)
        return;

    if (doV)
    {
        v = DV_Clamp(v, d->totV, d->visV);
        if (v == d->topV) doV = FALSE;
    }
    if (doH)
    {
        h = DV_Clamp(h, d->totH, d->visH);
        if (h == d->topH) doH = FALSE;
    }
    if (!doV && !doH)
        return;

    /* passing the window makes the datatype redraw itself */
    IDataTypes->SetDTAttrs(d->dto, _window(obj), NULL,
        doV ? DTA_TopVert  : TAG_IGNORE, v,
        doH ? DTA_TopHoriz : TAG_IGNORE, h,
        TAG_DONE);

    DV_SyncScroll(cl, obj, d);
}

static void DV_ScrollBy(Class *cl, Object *obj, struct DocViewData *d, int32 dv, int32 dh)
{
    DV_ScrollTo(cl, obj, d, dv != 0, d->topV + dv, dh != 0, d->topH + dh);
}

static uint32 DV_DoTrigger(Object *obj, struct DocViewData *d, uint32 function)
{
    if (d->dto == NULL || !d->added)
        return FALSE;

    return IDataTypes->DoDTMethod(d->dto, _window(obj), NULL,
                                  DTM_TRIGGER, NULL, function, NULL);
}

static uint32 DV_DoGoto(Object *obj, struct DocViewData *d, CONST_STRPTR node)
{
    if (d->dto == NULL || !d->added || node == NULL || !DV_Supports(d, DTM_GOTO))
        return FALSE;

    return IDataTypes->DoDTMethod(d->dto, _window(obj), NULL,
                                  DTM_GOTO, NULL, node, NULL);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

static uint32 DV_HandleUpdate(Class *cl, Object *obj, struct DocViewData *d,
                              struct TagItem *tags)
{
    struct TagItem *ti, *tstate = tags;
    BOOL sync = FALSE, scroll = FALSE;

    if (d->dto == NULL || tags == NULL)
        return 0;

    /* ignore updates from other gadgets in the same window */
    if ((ti = IUtility->FindTagItem(GA_ID, tags)) && ti->ti_Data != d->gadID)
        return 0;

    while ((ti = IUtility->NextTagItem(&tstate)))
    {
        switch (ti->ti_Tag)
        {
            case DTA_Busy:
            {
                BOOL busy = (BOOL)(ti->ti_Data != 0);
                if (busy != d->busy)
                {
                    d->busy = busy;
                    DV_Notify(cl, obj, MUIA_DocView_Busy, busy);
                }
                break;
            }

            case DTA_Title:
                CopyStr(d->title, (CONST_STRPTR)ti->ti_Data, sizeof(d->title));
                DV_Notify(cl, obj, MUIA_DocView_Title, (uint32)d->title);
                break;

            case DTA_Sync:
                sync = TRUE;
                break;

            case DTA_TopVert:   case DTA_VisibleVert:   case DTA_TotalVert:
            case DTA_TopHoriz:  case DTA_VisibleHoriz:  case DTA_TotalHoriz:
                scroll = TRUE;
                break;

            case DTA_ErrorNumber:
                if (ti->ti_Data)
                    DV_SetError(cl, obj, d, (int32)ti->ti_Data);
                break;
        }
    }

    if (sync)
    {
        if (d->added)
            IDataTypes->RefreshDTObjects(d->dto, _window(obj), NULL, TAG_DONE);
        DV_UpdateTriggers(cl, obj, d);
    }

    if (sync || scroll)
        DV_SyncScroll(cl, obj, d);

    return MUI_EventHandlerRC_Eat;
}

static uint32 DV_HandleKey(Class *cl, Object *obj, struct DocViewData *d,
                           struct IntuiMessage *im)
{
    Object *active = NULL;
    BOOL    shift;
    int32   page, hpage;
    ULONG   fn;

    if (d->dto == NULL || !d->added || (im->Code & IECODE_UP_PREFIX))
        return 0;

    /* react if we are the active object, or nothing is active and the
       pointer is over us (clicks go to the gadget, not to MUI)        */
    IIntuition->GetAttr(MUIA_Window_ActiveObject, _win(obj), (uint32 *)&active);
    if (active != obj && !(active == NULL && DV_Inside(obj, im->MouseX, im->MouseY)))
        return 0;

    shift = (BOOL)((im->Qualifier & (IEQUALIFIER_LSHIFT | IEQUALIFIER_RSHIFT)) != 0);
    page  = d->visV > 1 ? d->visV - 1 : 1;
    hpage = d->visH > 1 ? d->visH - 1 : 1;

    switch (im->Code)
    {
        case DV_KEY_UP:       DV_ScrollBy(cl, obj, d, shift ? -page : -1, 0);  break;
        case DV_KEY_DOWN:     DV_ScrollBy(cl, obj, d, shift ?  page :  1, 0);  break;
        case DV_KEY_LEFT:     DV_ScrollBy(cl, obj, d, 0, shift ? -hpage : -1); break;
        case DV_KEY_RIGHT:    DV_ScrollBy(cl, obj, d, 0, shift ?  hpage :  1); break;
        case DV_KEY_PAGEUP:   DV_ScrollBy(cl, obj, d, -page, 0);               break;
        case DV_KEY_PAGEDOWN: DV_ScrollBy(cl, obj, d,  page, 0);               break;
        case DV_KEY_SPACE:    DV_ScrollBy(cl, obj, d, shift ? -page : page, 0); break;
        case DV_KEY_HOME:     DV_ScrollTo(cl, obj, d, TRUE, 0,       FALSE, 0); break;
        case DV_KEY_END:      DV_ScrollTo(cl, obj, d, TRUE, d->totV, FALSE, 0); break;

        case DV_KEY_TAB:
            fn = shift ? STM_PREV_FIELD : STM_NEXT_FIELD;
            if (!(d->triggerMask & DOCVIEW_TRIGGER_BIT(fn)))
                return 0;               /* let MUI use Tab for the cycle chain */
            DV_DoTrigger(obj, d, fn);
            break;

        case DV_KEY_RETURN:
        case DV_KEY_ENTER:
            if (!(d->triggerMask & DOCVIEW_TRIGGER_BIT(STM_ACTIVATE_FIELD)))
                return 0;
            DV_DoTrigger(obj, d, STM_ACTIVATE_FIELD);
            break;

        case DV_KEY_BACKSPACE:
            if (!(d->triggerMask & DOCVIEW_TRIGGER_BIT(STM_RETRACE)))
                return 0;
            DV_DoTrigger(obj, d, STM_RETRACE);
            break;

        default:
            return 0;
    }

    return MUI_EventHandlerRC_Eat;
}

/* ------------------------------------------------------------------ */
/* BOOPSI / MUI methods                                                */
/* ------------------------------------------------------------------ */

static uint32 DV_New(Class *cl, Object *obj, struct opSet *msg)
{
    struct TagItem extra[] =
    {
        { MUIA_FillArea, FALSE },   /* never paint over the gadget */
        { TAG_MORE,      (uint32)msg->ops_AttrList }
    };
    struct opSet newMsg;
    struct DocViewData *d;
    struct TagItem *tags = msg->ops_AttrList;
    CONST_STRPTR file;

    newMsg.MethodID     = OM_NEW;
    newMsg.ops_AttrList = extra;
    newMsg.ops_GInfo    = msg->ops_GInfo;

    obj = (Object *)IIntuition->IDoSuperMethodA(cl, obj, (Msg)&newMsg);
    if (obj == NULL)
        return 0;

    d = INST_DATA(cl, obj);
    memset(d, 0, sizeof(*d));

    d->gadID            = nextGadID++;
    d->ehn.ehn_Priority = 0;
    d->ehn.ehn_Flags    = 0;
    d->ehn.ehn_Object   = obj;
    d->ehn.ehn_Class    = cl;
    d->ehn.ehn_Events   = DV_IDCMP;

    d->groupID = IUtility->GetTagData(MUIA_DocView_GroupID, 0, tags);
    d->node    = DupStr((CONST_STRPTR)IUtility->GetTagData(MUIA_DocView_Node, 0, tags));
    d->vscroll = (Object *)IUtility->GetTagData(MUIA_DocView_VScroller, 0, tags);
    d->hscroll = (Object *)IUtility->GetTagData(MUIA_DocView_HScroller, 0, tags);

    if (d->vscroll)
        IIntuition->IDoMethod(d->vscroll, MUIM_Notify, MUIA_Prop_First, MUIV_EveryTime,
                              obj, 3, MUIM_Set, MUIA_DocView_TopVert, MUIV_TriggerValue);
    if (d->hscroll)
        IIntuition->IDoMethod(d->hscroll, MUIM_Notify, MUIA_Prop_First, MUIV_EveryTime,
                              obj, 3, MUIM_Set, MUIA_DocView_TopHoriz, MUIV_TriggerValue);

    file = (CONST_STRPTR)IUtility->GetTagData(MUIA_DocView_File, 0, tags);
    if (file)
        DV_Load(cl, obj, d, file);

    return (uint32)obj;
}

static uint32 DV_Dispose(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    /* MUIM_Hide has already run, so the gadget is not in a window */
    if (d->dto)
    {
        IDataTypes->DisposeDTObject(d->dto);
        d->dto = NULL;
    }
    FreeStr(&d->file);
    FreeStr(&d->node);

    return IIntuition->IDoSuperMethodA(cl, obj, msg);
}

static uint32 DV_Set(Class *cl, Object *obj, struct opSet *msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);
    struct TagItem *tags = msg->ops_AttrList;
    struct TagItem *tstate = tags, *ti;
    BOOL newNode = FALSE;

    while ((ti = IUtility->NextTagItem(&tstate)))
    {
        switch (ti->ti_Tag)
        {
            case MUIA_DocView_Node:
                FreeStr(&d->node);
                d->node = DupStr((CONST_STRPTR)ti->ti_Data);
                newNode = (BOOL)(d->node != NULL);
                break;

            case MUIA_DocView_TopVert:
                DV_ScrollTo(cl, obj, d, TRUE, (int32)ti->ti_Data, FALSE, 0);
                break;

            case MUIA_DocView_TopHoriz:
                DV_ScrollTo(cl, obj, d, FALSE, 0, TRUE, (int32)ti->ti_Data);
                break;
        }
    }

    /* File last, so a Node given in the same call applies to it */
    if ((ti = IUtility->FindTagItem(MUIA_DocView_File, tags)))
    {
        DV_Load(cl, obj, d, (CONST_STRPTR)ti->ti_Data);
    }
    else if (newNode && d->dto && d->added)
    {
        DV_DoGoto(obj, d, d->node);
        FreeStr(&d->node);
    }

    return IIntuition->IDoSuperMethodA(cl, obj, (Msg)msg);
}

static uint32 DV_Get(Class *cl, Object *obj, struct opGet *msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);
    uint32 *store = msg->opg_Storage;

    switch (msg->opg_AttrID)
    {
        case MUIA_DocView_File:         *store = (uint32)d->file;        return TRUE;
        case MUIA_DocView_Title:        *store = (uint32)d->title;       return TRUE;
        case MUIA_DocView_Busy:         *store = d->busy;                return TRUE;
        case MUIA_DocView_Loaded:       *store = (d->dto != NULL);       return TRUE;
        case MUIA_DocView_TriggerMask:  *store = d->triggerMask;         return TRUE;
        case MUIA_DocView_Triggers:     *store = (uint32)d->triggers;    return TRUE;
        case MUIA_DocView_DataTypeName: *store = (uint32)d->dtName;      return TRUE;
        case MUIA_DocView_BaseName:     *store = (uint32)d->baseName;    return TRUE;
        case MUIA_DocView_GroupName:    *store = (uint32)d->groupName;   return TRUE;
        case MUIA_DocView_ErrorText:    *store = (uint32)d->errorText;   return TRUE;
        case MUIA_DocView_Object:       *store = (uint32)d->dto;         return TRUE;
        case MUIA_DocView_TopVert:      *store = (uint32)d->topV;        return TRUE;
        case MUIA_DocView_TopHoriz:     *store = (uint32)d->topH;        return TRUE;
        case MUIA_DocView_TotalVert:    *store = (uint32)d->totV;        return TRUE;
        case MUIA_DocView_TotalHoriz:   *store = (uint32)d->totH;        return TRUE;
        case MUIA_DocView_VisibleVert:  *store = (uint32)d->visV;        return TRUE;
        case MUIA_DocView_VisibleHoriz: *store = (uint32)d->visH;        return TRUE;
    }

    return IIntuition->IDoSuperMethodA(cl, obj, (Msg)msg);
}

static uint32 DV_AskMinMax(Class *cl, Object *obj, struct MUIP_AskMinMax *msg)
{
    IIntuition->IDoSuperMethodA(cl, obj, (Msg)msg);

    msg->MinMaxInfo->MinWidth  += 64;
    msg->MinMaxInfo->DefWidth  += 400;
    msg->MinMaxInfo->MaxWidth   = MUI_MAXMAX;

    msg->MinMaxInfo->MinHeight += 32;
    msg->MinMaxInfo->DefHeight += 300;
    msg->MinMaxInfo->MaxHeight  = MUI_MAXMAX;

    return 0;
}

static uint32 DV_Setup(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    if (!IIntuition->IDoSuperMethodA(cl, obj, msg))
        return FALSE;

    IIntuition->IDoMethod(_win(obj), MUIM_Window_AddEventHandler, &d->ehn);
    d->ehnAdded = TRUE;

    return TRUE;
}

static uint32 DV_Cleanup(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    if (d->ehnAdded)
    {
        IIntuition->IDoMethod(_win(obj), MUIM_Window_RemEventHandler, &d->ehn);
        d->ehnAdded = FALSE;
    }

    return IIntuition->IDoSuperMethodA(cl, obj, msg);
}

static uint32 DV_Show(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    if (!IIntuition->IDoSuperMethodA(cl, obj, msg))
        return FALSE;

    d->shown = TRUE;
    DV_Attach(obj, d);

    return TRUE;
}

static uint32 DV_Hide(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    DV_Detach(obj, d);
    d->shown = FALSE;

    return IIntuition->IDoSuperMethodA(cl, obj, msg);
}

static uint32 DV_Draw(Class *cl, Object *obj, struct MUIP_Draw *msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    IIntuition->IDoSuperMethodA(cl, obj, (Msg)msg);

    if (msg->flags & MADF_DRAWOBJECT)
    {
        if (d->dto && d->added)
        {
            IDataTypes->RefreshDTObjects(d->dto, _window(obj), NULL, TAG_DONE);
        }
        else
        {
            IIntuition->IDoMethod(obj, MUIM_DrawBackground,
                _mleft(obj), _mtop(obj), _mwidth(obj), _mheight(obj),
                _mleft(obj), _mtop(obj), 0);
        }
    }

    return 0;
}

static uint32 DV_HandleEvent(Class *cl, Object *obj, struct MUIP_HandleEvent *msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);
    struct IntuiMessage *im = msg->imsg;

    if (im == NULL)
        return 0;

    switch (im->Class)
    {
        case IDCMP_IDCMPUPDATE:
            return DV_HandleUpdate(cl, obj, d, (struct TagItem *)im->IAddress);

        case IDCMP_RAWKEY:
            return DV_HandleKey(cl, obj, d, im);

#ifdef IDCMP_EXTENDEDMOUSE
        case IDCMP_EXTENDEDMOUSE:
            if (im->Code == IMSGCODE_INTUIWHEELDATA && d->added &&
                DV_Inside(obj, im->MouseX, im->MouseY))
            {
                struct IntuiWheelData *iwd = (struct IntuiWheelData *)im->IAddress;
                DV_ScrollBy(cl, obj, d, iwd->WheelY * DV_WHEEL_LINES,
                                        iwd->WheelX * DV_WHEEL_LINES);
                return MUI_EventHandlerRC_Eat;
            }
            break;
#endif
    }

    return 0;
}

/* ---- class methods ---- */

static uint32 DV_Trigger(Class *cl, Object *obj, struct MUIP_DocView_Trigger *msg)
{
    return DV_DoTrigger(obj, INST_DATA(cl, obj), msg->Function);
}

static uint32 DV_Goto(Class *cl, Object *obj, struct MUIP_DocView_Goto *msg)
{
    return DV_DoGoto(obj, INST_DATA(cl, obj), msg->Node);
}

static uint32 DV_Reload(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);
    return DV_Load(cl, obj, d, d->file);
}

static uint32 DV_Copy(Class *cl, Object *obj, Msg msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);

    if (!DV_Supports(d, DTM_COPY))
        return FALSE;

    return IDataTypes->DoDTMethod(d->dto, d->added ? _window(obj) : NULL, NULL,
                                  DTM_COPY, NULL);
}

static uint32 DV_SaveRaw(Class *cl, Object *obj, struct MUIP_DocView_SaveRaw *msg)
{
    struct DocViewData *d = INST_DATA(cl, obj);
    BPTR   fh;
    uint32 rc;

    if (msg->File == NULL || !DV_Supports(d, DTM_WRITE))
        return FALSE;

    fh = IDOS->Open(msg->File, MODE_NEWFILE);
    if (fh == ZERO)
        return FALSE;

    rc = IDataTypes->DoDTMethod(d->dto, d->added ? _window(obj) : NULL, NULL,
                                DTM_WRITE, NULL, fh, DTWM_RAW, NULL);
    IDOS->Close(fh);

    if (!rc)
        IDOS->Delete(msg->File);

    return rc;
}

static uint32 DV_SupportsMethod(Class *cl, Object *obj, struct MUIP_DocView_Supports *msg)
{
    return DV_Supports(INST_DATA(cl, obj), msg->DTMethod);
}

/* ------------------------------------------------------------------ */
/* Dispatcher and class creation                                       */
/* ------------------------------------------------------------------ */

static uint32 DocView_Dispatcher(Class *cl, Object *obj, Msg msg)
{
    switch (msg->MethodID)
    {
        case OM_NEW:               return DV_New(cl, obj, (struct opSet *)msg);
        case OM_DISPOSE:           return DV_Dispose(cl, obj, msg);
        case OM_SET:               return DV_Set(cl, obj, (struct opSet *)msg);
        case OM_GET:               return DV_Get(cl, obj, (struct opGet *)msg);
        case MUIM_AskMinMax:       return DV_AskMinMax(cl, obj, (struct MUIP_AskMinMax *)msg);
        case MUIM_Setup:           return DV_Setup(cl, obj, msg);
        case MUIM_Cleanup:         return DV_Cleanup(cl, obj, msg);
        case MUIM_Show:            return DV_Show(cl, obj, msg);
        case MUIM_Hide:            return DV_Hide(cl, obj, msg);
        case MUIM_Draw:            return DV_Draw(cl, obj, (struct MUIP_Draw *)msg);
        case MUIM_HandleEvent:     return DV_HandleEvent(cl, obj, (struct MUIP_HandleEvent *)msg);

        case MUIM_DocView_Trigger:  return DV_Trigger(cl, obj, (struct MUIP_DocView_Trigger *)msg);
        case MUIM_DocView_Goto:     return DV_Goto(cl, obj, (struct MUIP_DocView_Goto *)msg);
        case MUIM_DocView_Reload:   return DV_Reload(cl, obj, msg);
        case MUIM_DocView_Copy:     return DV_Copy(cl, obj, msg);
        case MUIM_DocView_SaveRaw:  return DV_SaveRaw(cl, obj, (struct MUIP_DocView_SaveRaw *)msg);
        case MUIM_DocView_Supports: return DV_SupportsMethod(cl, obj, (struct MUIP_DocView_Supports *)msg);
    }

    return IIntuition->IDoSuperMethodA(cl, obj, msg);
}

struct MUI_CustomClass *DocView_Create(void)
{
    if (DocViewClass == NULL)
    {
        DocViewClass = IMUIMaster->MUI_CreateCustomClass(NULL, MUIC_Area, NULL,
                           sizeof(struct DocViewData), (APTR)DocView_Dispatcher);
    }
    return DocViewClass;
}

void DocView_Delete(void)
{
    if (DocViewClass)
    {
        IMUIMaster->MUI_DeleteCustomClass(DocViewClass);
        DocViewClass = NULL;
    }
}
