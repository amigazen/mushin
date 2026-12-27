/*
    Copyright (C) 2002-2020, The AROS Development Team. All rights reserved.
    Copyright (C) 2026, amigazen project. All rights reserved.
*/

#include <exec/types.h>
#include <clib/alib_protos.h>
#include <libraries/commodities.h>
#include <proto/commodities.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/utility.h>
#include <proto/muimaster.h>

#include "muimaster_intern.h"
#include "mui.h"
#include "support.h"
#include "area_macros.h"

#include "notify.h"

/* Define RAWARG macro for RawDoFmt */
#ifndef RAWARG
#define RAWARG APTR
#endif

#define MYDEBUG
#include "debug.h"

extern struct Library *MUIMasterBase;


/*
 * RawDoFmt() passes the character in D0 and the PutChData pointer in A3, so
 * these two callbacks must be declared with those registers. AROS_UFH2S
 * expands to the NDK __REG__ form on SAS/C
 * (support_amigaos.h), so it is used unconditionally here - a plain
 * stack-argument C function would read both arguments from the wrong place.
 */
AROS_UFH2S(void, cpy_func,
    AROS_UFHA(UBYTE, chr, D0),
    AROS_UFHA(STRPTR *, strPtrPtr, A3))
{
    AROS_USERFUNC_INIT

    *(UBYTE *)(*strPtrPtr)++ = chr;

    AROS_USERFUNC_EXIT
}

AROS_UFH2S(void, len_func,
    AROS_UFHA(UBYTE, chr, D0),
    AROS_UFHA(LONG *, lenPtr, A3))
{
    AROS_USERFUNC_INIT

    (*lenPtr)++;

    AROS_USERFUNC_EXIT
}


/*
 * Notify class is superclass of all other MUI classes.
 */

/*
MUIA_ApplicationObject [..G]   done
MUIA_AppMessage [..G]          done
MUIA_HelpLine [ISG]            done
MUIA_HelpNode [ISG]            done
MUIA_NoNotify [.S.]            done
MUIA_ObjectID [ISG]            done
MUIA_Parent [..G]              done
MUIA_Revision [..G]            done
MUIA_UserData [ISG]            done
MUIA_Version [..G]             done

MUIM_CallHook                  done
MUIM_Export                    dummy & redefine in subclasses w/ children
MUIM_FindUData                 redefine in subclasses w/ children
MUIM_GetConfigItem
MUIM_GetUData                  redefine in subclasses w/ children
MUIM_Import                    dummy & redefine in subclasses w/ children
MUIM_KillNotify                done
MUIM_KillNotifyObj             done (semantic ?)
MUIM_MultiSet                  done
MUIM_NoNotifySet               done
MUIM_Notify                    done
MUIM_Set                       done
MUIM_SetAsString               done
MUIM_SetUData                  redefine in subclasses w/ children
MUIM_SetUDataOnce              redefine in subclasses w/ children
MUIM_WriteLong                 done
MUIM_WriteString               done
*/

static const int __version = 1;
static const int __revision = 1;

struct MUI_NotifyAttributes
{
    STRPTR                 na_HelpNode;
    LONG                   na_HelpLine;
    struct AppMessage     *na_AppMessage;
};

/*
 * Notification handler
 */
typedef struct NotifyNode
{
    struct MinNode nn_Node;
    BOOL nn_Active;     /* TRUE if notification is currently being handled */
                        /* It's used to prevent loops */
    ULONG nn_TrigAttr;
    IPTR nn_TrigVal;
    APTR nn_DestObj;
    ULONG nn_NumParams;
    IPTR *nn_Params;    /* FIXME: use nn_Params[1] and tweak stuff below */
    IPTR *nn_NewParams; /* For MUIV_EveryTime */
    ULONG nn_Serial;    /* Order of creation within the table */
    BOOL nn_Retired;    /* Killed, but a delivery is still running */
} *NNode;

typedef struct NotifyNodeIX
{
    struct NotifyNode nn;
    IX ix;
} *NNodeIX;

/*
 * The notifications of one object.  mnd_NotifyList is public instance data
 * and is typed as a MinList pointer, so the list has to be the first member.
 *
 * A notification method may do anything, including killing notifications on
 * the object that is being set or disposing that object.  Nothing is
 * unlinked or freed while a delivery is running: a killed node is only
 * marked retired, and nt_Busy counts the deliveries, nested ones included.
 * The delivery that brings nt_Busy back to 0 sweeps the retired nodes.  The
 * list therefore never changes under a loop, except by growing at its tail.
 */
struct NotifyTable
{
    struct MinList nt_Nodes;
    ULONG nt_NextSerial;
    ULONG nt_Busy;
    BOOL nt_Sweep;      /* At least one node is retired */
    BOOL nt_Orphaned;   /* The object is gone, the table goes with the sweep */
};

static struct NotifyNode *CreateNNode(struct MUI_NotifyData *data,
    struct MUIP_Notify *msg)
{
    ULONG i, paramsize;

    struct NotifyNode *nnode;

    if ((msg->TrigAttr == MUIA_Window_InputEvent)
        && (msg->TrigVal != MUIV_EveryTime))
    {
        IX ix = { IX_VERSION };

        if (ParseIX((CONST_STRPTR) msg->TrigVal, &ix) != 0)
            return NULL;

        if ((nnode =
                (struct NotifyNode *)mui_alloc_struct(struct NotifyNodeIX)))
        {
            ((struct NotifyNodeIX *)nnode)->ix = ix;
        }
    }
    else
    {
        nnode = mui_alloc_struct(struct NotifyNode);
    }

    if (!nnode)
        return NULL;

    nnode->nn_Active = FALSE;
    nnode->nn_TrigAttr = msg->TrigAttr;
    nnode->nn_TrigVal = msg->TrigVal;
    nnode->nn_DestObj = msg->DestObj;
    nnode->nn_NumParams = msg->FollowParams;

    /* Allocate one more IPTR (FollowParams + 1) as some ext apps/classes
       forget trailing NULLs in methods like MUIM_MultiSet and MUI seems
       like it can live with that (without crashing) */

    paramsize = (msg->FollowParams + 1);
    if (msg->TrigVal == MUIV_EveryTime)
    {
        paramsize *= 2;
    }

    if ((nnode->nn_Params = (IPTR *) mui_alloc(paramsize * sizeof(IPTR))))
    {
        IPTR *par = (IPTR *) & msg->FollowParams;

        for (i = 0; i < msg->FollowParams; i++)
        {
            nnode->nn_Params[i] = *(par + i + 1);
        }

        if (msg->TrigVal == MUIV_EveryTime)
        {
            nnode->nn_NewParams = nnode->nn_Params + msg->FollowParams + 1;
            for (i = 0; i < msg->FollowParams; i++)
            {
                nnode->nn_NewParams[i] = *(par + i + 1);
            }
        }

        return nnode;
    }

    mui_free(nnode);

    return NULL;
}

static void FreeNNode(NNode nnode)
{
    mui_free(nnode->nn_Params);
    mui_free(nnode);
}

/*
 * Free every retired node, and the table itself once its object is gone.
 * Must not be called while nt_Busy is non-zero.
 */
static void SweepNotifyTable(struct NotifyTable *table)
{
    struct MinNode *node;
    struct MinNode *succ;

    node = table->nt_Nodes.mlh_Head;
    while ((succ = node->mln_Succ) != NULL)
    {
        if (((NNode) node)->nn_Retired)
        {
            Remove((struct Node *)node);
            FreeNNode((NNode) node);
        }
        node = succ;
    }
    table->nt_Sweep = FALSE;

    if (table->nt_Orphaned)
        mui_free(table);
}

/*
 * Kill the first live notification on attr.  dest is only compared when
 * match_dest is set.  Returns 1 if there was one, else 0.
 */
static IPTR KillFirstNotify(struct MUI_NotifyData *data, ULONG attr,
    BOOL match_dest, APTR dest)
{
    struct NotifyTable *table;
    struct MinNode *node;
    NNode nnode;

    table = (struct NotifyTable *)data->mnd_NotifyList;
    if (table == NULL)
        return 0;

    for (node = table->nt_Nodes.mlh_Head; node->mln_Succ != NULL;
        node = node->mln_Succ)
    {
        nnode = (NNode) node;
        if (nnode->nn_Retired || nnode->nn_TrigAttr != attr)
            continue;
        if (match_dest && nnode->nn_DestObj != dest)
            continue;

        nnode->nn_Retired = TRUE;
        table->nt_Sweep = TRUE;
        if (table->nt_Busy == 0)
            SweepNotifyTable(table);
        return 1;
    }
    return 0;
}


IPTR Notify__OM_SET(struct IClass *cl, Object *obj, struct opSet *msg);

/*
 * OM_NEW
 */
IPTR Notify__OM_NEW(struct IClass *cl, Object *obj, struct opSet *msg)
{
    struct MUI_NotifyData *data;
    struct TagItem *tags = msg->ops_AttrList;
    struct TagItem *tag;

    obj = (Object *) DoSuperMethodA(cl, obj, (Msg) msg);
    if (!obj)
        return FALSE;

    data = INST_DATA(cl, obj);

    data->mnd_Attributes = mui_alloc_struct(struct MUI_NotifyAttributes);
    if (data->mnd_Attributes == NULL)
    {
        CoerceMethod(cl, obj, OM_DISPOSE);
        return FALSE;
    }

    while ((tag = NextTagItem(&tags)) != NULL)
    {
        switch (tag->ti_Tag)
        {
        case MUIA_HelpLine:
            data->mnd_Attributes->na_HelpLine = (LONG) tag->ti_Data;
            break;

        case MUIA_HelpNode:
            data->mnd_Attributes->na_HelpNode = (STRPTR) tag->ti_Data;
            break;

        case MUIA_ObjectID:
            data->mnd_ObjectID = (ULONG) tag->ti_Data;
            break;

        case MUIA_UserData:
            data->mnd_UserData = (IPTR) tag->ti_Data;
            break;
        }
    }

    return (IPTR) obj;
}


/*
 * OM_DISPOSE
 */
IPTR Notify__OM_DISPOSE(struct IClass *cl, Object *obj, Msg msg)
{
    struct MinNode *node;
    struct NotifyTable *table;
    struct MUI_NotifyData *data = INST_DATA(cl, obj);

    ZuneTrace("zune: Notify DISPOSE obj=%lx attrs=%lx nlist=%lx\n",
        (ULONG) obj, (ULONG) data->mnd_Attributes,
        (ULONG) data->mnd_NotifyList);

    if (data->mnd_Attributes)
    {
        mui_free(data->mnd_Attributes);
        data->mnd_Attributes = NULL;
    }

    table = (struct NotifyTable *)data->mnd_NotifyList;
    if (table != NULL)
    {
        data->mnd_NotifyList = NULL;
        for (node = table->nt_Nodes.mlh_Head; node->mln_Succ != NULL;
            node = node->mln_Succ)
            ((NNode) node)->nn_Retired = TRUE;
        table->nt_Orphaned = TRUE;

        /* If one of our own notifications is disposing us, OM_SET further
         * up the stack still holds the table and does the sweep. */
        if (table->nt_Busy == 0)
            SweepNotifyTable(table);
    }

    ZuneTrace("zune: Notify DISPOSE super obj=%lx\n", (ULONG) obj);
    {
        IPTR rc;

        rc = DoSuperMethodA(cl, obj, msg);
        ZuneTrace("zune: Notify DISPOSE done obj=%lx\n", (ULONG) obj);
        return rc;
    }
}

/* TRUE if obj belongs to the public class id or to a subclass of it. */
static BOOL IsKindOf(Object *obj, CONST_STRPTR id)
{
    struct IClass *c;

    for (c = OCLASS(obj); c != NULL; c = c->cl_Super)
    {
        if (c->cl_ID != NULL && strcmp((char *)c->cl_ID, (char *)id) == 0)
            return TRUE;
    }
    return FALSE;
}

/*
 * The window an object belongs to, or NULL.  Only Area objects have the
 * render info that _win() reads.  Menu items are plain Notify objects, so
 * climb from them to the first ancestor that is an Area or the window.
 */
static Object *FindNotifyWindow(Object *obj)
{
    while (obj != NULL)
    {
        if (IsKindOf(obj, MUIC_Area))
            return muiRenderInfo(obj) != NULL ? _win(obj) : NULL;
        if (IsKindOf(obj, MUIC_Window))
            return obj;
        obj = muiNotifyData(obj)->mnd_ParentObject;
    }
    return NULL;
}

/* Translate the MUIV_Notify_#? placeholders.  NULL: nobody to notify. */
static Object *FindNotifyDest(Object *obj, APTR dest)
{
    switch ((IPTR) dest)
    {
    case MUIV_Notify_Self:
        return obj;

    case MUIV_Notify_Window:
        return FindNotifyWindow(obj);

    case MUIV_Notify_Application:
        /* Not connected to an application yet */
        if (muiGlobalInfo(obj) == NULL)
            return NULL;
        return _app(obj);

    case MUIV_Notify_Parent:
        return muiNotifyData(obj)->mnd_ParentObject;
    }
    return (Object *) dest;
}

static void check_notify(NNode nnode, Object *obj, struct TagItem *tag)
{
    IPTR *params;
    APTR destobj;
    int i;
    BOOL donotify = FALSE;

    /* is it the good attribute? */
    if (tag->ti_Tag != nnode->nn_TrigAttr)
        return;

    if (nnode->nn_TrigVal == MUIV_EveryTime)
    {
        donotify = TRUE;
    }
    else if (nnode->nn_TrigAttr == MUIA_Window_InputEvent)
    {
        if (MatchIX((struct InputEvent *)tag->ti_Data,
                &((struct NotifyNodeIX *)nnode)->ix))
        {
            donotify = TRUE;
        }
    }
    else if (nnode->nn_TrigVal == tag->ti_Data)
    {
        donotify = TRUE;
    }

    if (nnode->nn_TrigAttr == MUIA_Window_CloseRequest)
    {
        ZuneTrace("zune: notify CloseRequest trig=%lx data=%lx fire=%ld dest=%lx\n",
            (ULONG) nnode->nn_TrigVal, (ULONG) tag->ti_Data,
            donotify ? 1L : 0L, (ULONG) nnode->nn_DestObj);
    }

    /* Is the notification already being performed? */
    if (donotify && nnode->nn_Active)
    {
        static int counter;

        bug("%s: MUI Notification loop detected! (#%d)\n", FindTask(NULL)->tc_Node.ln_Name, counter++);
#if DEBUG
        D(bug("  Source object: 0x%p", obj));

        switch ((IPTR) nnode->nn_DestObj)
        {
        case MUIV_Notify_Application:
            D(bug("  Dest object: 0x%p (MUIV_Notify_Application)\n",
                    _app(obj)));
            break;
        case MUIV_Notify_Self:
            D(bug("  Dest object: 0x%p (MUIV_Notify_Self)\n", obj));
            destobj = obj;
            break;
        case MUIV_Notify_Window:
            if (muiRenderInfo(obj)) /* otherwise _win(obj) does NULL access! */
            {
                D(bug("  Dest object: 0x%p (MUIV_Notify_Window)\n",
                        _win(obj)));
            }
            else
            {
                D(bug("  Dest object: INVALID "
                    "(MUIV_Notify_Window, but no muiRenderInfo)\n"));
            }
            break;
        default:
            D(bug("  Dest object: 0x%p\n", nnode->nn_DestObj));
            break;
        }
        D(bug("  Attribute: 0x%08x   Value: %p\n", tag->ti_Tag,
                tag->ti_Data));

#endif
        return;
    }

    if (donotify)
    {
        destobj = FindNotifyDest(obj, nnode->nn_DestObj);
        if (destobj == NULL)
            return;

        params = nnode->nn_Params;
        if (nnode->nn_TrigVal == MUIV_EveryTime)
        {
            params = nnode->nn_NewParams;

            for (i = 1; i < nnode->nn_NumParams; i++)
            {
                switch (nnode->nn_Params[i])
                {
                case MUIV_TriggerValue:
                    params[i] = tag->ti_Data;
                    break;

                case MUIV_NotTriggerValue:
                    params[i] = !tag->ti_Data;
                    break;
                }
            }
        }

        nnode->nn_Active = TRUE;

        /* call method */
        DoMethodA(destobj, (Msg) params);

        /* obj may be gone by now.  The node is not: see NotifyTable. */
        nnode->nn_Active = FALSE;
    }
}

/*
 * Run the notifications that match one attribute.  A method may add more
 * notifications to this object; those carry a serial of limit or above and
 * wait for the next set(), otherwise a method that kills and re-adds its
 * own notification would be called forever.
 */
static void DeliverNotify(struct NotifyTable *table, Object *obj,
    struct TagItem *tag)
{
    struct MinNode *node;
    NNode nnode;
    ULONG limit;

    limit = table->nt_NextSerial;
    for (node = table->nt_Nodes.mlh_Head; node->mln_Succ != NULL;
        node = node->mln_Succ)
    {
        nnode = (NNode) node;
        if ((LONG) (nnode->nn_Serial - limit) >= 0)
            break;
        if (!nnode->nn_Retired)
            check_notify(nnode, obj, tag);
        if (table->nt_Orphaned)
            break;
    }
}

/*
 * OM_SET
 */
IPTR Notify__OM_SET(struct IClass *cl, Object *obj, struct opSet *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);
    struct TagItem *tags = msg->ops_AttrList;
    BOOL no_notify = FALSE;
    struct TagItem *tag;
    struct NotifyTable *table;

    /* There are many ways to find out what tag items provided by set()
     ** we do know. The best way should be using NextTagItem() and simply
     ** browsing through the list.
     */
    while ((tag = NextTagItem(&tags)) != NULL)
    {
        switch (tag->ti_Tag)
        {
      case MUIA_AppMessage:
          data->mnd_Attributes->na_AppMessage = (struct AppMessage *)tag->ti_Data;
          break;

        case MUIA_HelpLine:
            data->mnd_Attributes->na_HelpLine = (LONG) tag->ti_Data;
            break;

        case MUIA_HelpNode:
            data->mnd_Attributes->na_HelpNode = (STRPTR) tag->ti_Data;
            break;

        case MUIA_NoNotify:
            if (tag->ti_Data == TRUE)
                no_notify = TRUE;
            break;

        case MUIA_ObjectID:
            data->mnd_ObjectID = (ULONG) tag->ti_Data;
            break;

        case MUIA_UserData:
            data->mnd_UserData = tag->ti_Data;
            break;
        }
    }

    /*
     * check for notifications
     */
    table = (struct NotifyTable *)data->mnd_NotifyList;
    if (table == NULL || no_notify)
        return 0;

    /* From the first method call on, only table is safe to look at: obj and
     * data are gone if that method disposed the object. */
    table->nt_Busy++;
    tags = msg->ops_AttrList;
    while (!table->nt_Orphaned && (tag = NextTagItem(&tags)) != NULL)
        DeliverNotify(table, obj, tag);
    table->nt_Busy--;

    if (table->nt_Busy == 0 && (table->nt_Sweep || table->nt_Orphaned))
        SweepNotifyTable(table);

    return 0;
}


/*
 * OM_GET
 */
IPTR Notify__OM_GET(struct IClass *cl, Object *obj, struct opGet *msg)
{
/* small macro to simplify return value storage */
#define STORE *(msg->opg_Storage)

    struct MUI_NotifyData *data = INST_DATA(cl, obj);

//kprintf("*** Notify->GET\n");
    switch (msg->opg_AttrID)
    {
    case MUIA_ApplicationObject:
        if (data->mnd_GlobalInfo)
            STORE = (IPTR) (data->mnd_GlobalInfo)->mgi_ApplicationObject;
        else
            STORE = 0;
        return TRUE;

    case MUIA_AppMessage:
        STORE = (IPTR) data->mnd_Attributes->na_AppMessage;
        return TRUE;

    case MUIA_HelpLine:
        STORE = (IPTR) data->mnd_Attributes->na_HelpLine;
        return TRUE;

    case MUIA_HelpNode:
        STORE = (IPTR) data->mnd_Attributes->na_HelpNode;
        return TRUE;

    case MUIA_ObjectID:
        STORE = (IPTR) data->mnd_ObjectID;
        return TRUE;

    case MUIA_Parent:
        STORE = (IPTR) data->mnd_ParentObject;
        return TRUE;

    case MUIA_Revision:
        STORE = __revision;
        return TRUE;

    case MUIA_UserData:
        STORE = data->mnd_UserData;
        return TRUE;

    case MUIA_Version:
        STORE = __version;
        return TRUE;
    }

    return DoSuperMethodA(cl, obj, (Msg) msg);
}


/*
 * MUIM_CallHook : Call a standard amiga callback hook, defined by a Hook
 * structure.
 */
IPTR Notify__MUIM_CallHook(struct IClass *cl, Object *obj,
    struct MUIP_CallHook *msg)
{
    if (msg->Hook->h_Entry)
        return CallHookPkt(msg->Hook, obj, &msg->param1);
    else
        return FALSE;
}


/*
 * MUIM_Export : to export an object's "contents" to a dataspace object.
 */
/* nothing to export */

/*
 * MUIM_FindUData : tests if the MUIA_UserData of the object
 * contains the given <udata> and returns the object pointer in this case.
 */
IPTR Notify__MUIM_FindUData(struct IClass *cl, Object *obj,
    struct MUIP_FindUData *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);

    if (data->mnd_UserData == msg->udata)
    {
        return (IPTR) obj;
    }
    return 0L;
}


/*
 * MUIM_GetUData : This method tests if the MUIA_UserData of the object
 * contains the given <udata> and gets <attr> to <storage> for itself
 * in this case.
 */
IPTR Notify__MUIM_GetUData(struct IClass *cl, Object *obj,
    struct MUIP_GetUData *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);

    if (data->mnd_UserData == msg->udata)
    {
        get(obj, msg->attr, msg->storage);
        return TRUE;
    }
    return FALSE;
}


/*
 * MUIM_Import : to import an object's "contents" from a dataspace object.
 */
/* nothing to import */

/*
 * MUIM_KillNotify : kills previously given notifications on specific attributes.
 */
IPTR Notify__MUIM_KillNotify(struct IClass *cl, Object *obj,
    struct MUIP_KillNotify *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);

    return KillFirstNotify(data, msg->TrigAttr, FALSE, NULL);
}


/*
 * MUIM_KillNotifyObj : originally undocumented !
 * Supposed to kill a notification with a given attr and a given dest.
 */
IPTR Notify__MUIM_KillNotifyObj(struct IClass *cl, Object *obj,
    struct MUIP_KillNotifyObj *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);

    return KillFirstNotify(data, msg->TrigAttr, TRUE, (APTR) msg->dest);
}


/*
 * MUIM_MultiSet : Set an attribute for multiple objects.
 */
IPTR Notify__MUIM_MultiSet(struct IClass *cl, Object *obj,
    struct MUIP_MultiSet *msg)
{
    IPTR *destobj_p;
    for (destobj_p = (IPTR *) & msg->obj; (*destobj_p) != 0; destobj_p++)
    {
        set((APTR) *destobj_p, msg->attr, msg->val);
    }
    return TRUE;
}


/*
 * MUIM_NoNotifySet : Acts like MUIM_Set but doesn't trigger any notification.
 */
IPTR Notify__MUIM_NoNotifySet(struct IClass *cl, Object *obj,
    struct MUIP_NoNotifySet *msg)
{
    return SetAttrs(obj, MUIA_NoNotify, TRUE, msg->attr, msg->val,
        TAG_DONE);
}


/*
 * MUIM_Notify : Add a notification event handler to an object.
 */
IPTR Notify__MUIM_Notify(struct IClass *cl, Object *obj,
    struct MUIP_Notify *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);
    struct NotifyTable *table;
    struct NotifyNode *nnode;

    if (msg->FollowParams < 1)
        return FALSE;

    table = (struct NotifyTable *)data->mnd_NotifyList;
    if (table == NULL)
    {
        table = mui_alloc_struct(struct NotifyTable);
        if (table == NULL)
            return FALSE;
        NewList((struct List *)&table->nt_Nodes);
        table->nt_NextSerial = 0;
        table->nt_Busy = 0;
        table->nt_Sweep = FALSE;
        table->nt_Orphaned = FALSE;
        data->mnd_NotifyList = &table->nt_Nodes;
    }

    nnode = CreateNNode(data, msg);
    if (NULL == nnode)
        return FALSE;

    nnode->nn_Retired = FALSE;
    nnode->nn_Serial = table->nt_NextSerial++;
    AddTail((struct List *)&table->nt_Nodes, (struct Node *)nnode);
    return TRUE;
}


/*
 * MUIM_Set : Set an attribute to a value, useful within a MUIM_Notify method.
 */
IPTR Notify__MUIM_Set(struct IClass *cl, Object *obj,
    struct MUIP_Set *msg)
{
    return set(obj, msg->attr, msg->val);
}

/*
 * MUIM_SetAsString : Set a (text kind) attribute to a string.
 */
IPTR Notify__MUIM_SetAsString(struct IClass *cl, Object *obj,
    struct MUIP_SetAsString *msg)
{
    STRPTR txt;
    LONG txt_len;

    txt_len = 0;
    RawDoFmt(msg->format, (RAWARG)&msg->val,
        (VOID_FUNC) AROS_ASMSYMNAME(len_func), &txt_len);

/*  D(bug("Notify_SetAsString: fmt=%s, txtlen=%d\n", msg->format, txt_len)); */
    txt = AllocVec(txt_len + 1, 0);
    if (NULL == txt)
        return FALSE;

    {
        STRPTR txtptr = txt;
        RawDoFmt(msg->format, (RAWARG)&msg->val,
            (VOID_FUNC) AROS_ASMSYMNAME(cpy_func), &txtptr);
    }

    set(obj, msg->attr, (IPTR) txt);
    FreeVec(txt);

    return TRUE;
}


/*
 * MUIM_SetUData : This method tests if the MUIA_UserData of the object
 * contains the given <udata> and sets <attr> to <val> for itself in this case.
 */
IPTR Notify__MUIM_SetUData(struct IClass *cl, Object *obj,
    struct MUIP_SetUData *msg)
{
    struct MUI_NotifyData *data = INST_DATA(cl, obj);

    if (data->mnd_UserData == msg->udata)
    {
        set(obj, msg->attr, msg->val);
        return TRUE;
    }
    return FALSE;
}


/*
 * MUIM_WriteLong : This method simply writes a longword somewhere to memory.
 */
IPTR Notify__MUIM_WriteLong(struct IClass *cl, Object *obj,
    struct MUIP_WriteLong *msg)
{
    *(msg->memory) = msg->val;
    return TRUE;
}


/*
 * MUIM_WriteString : This method simply copies a string somewhere to memory.
 */
IPTR Notify__MUIM_WriteString(struct IClass *cl, Object *obj,
    struct MUIP_WriteString *msg)
{
    strcpy(msg->memory, msg->str);
    return TRUE;
}

/**************************************************************************
 MUIM_ConnectParent
**************************************************************************/
IPTR Notify__MUIM_ConnectParent(struct IClass *cl, Object *obj,
    struct MUIP_ConnectParent *msg)
{
    //struct MUI_NotifyData *data = INST_DATA(cl, obj);

    /* Objects only have parents if they are inside a group or family object;
     ** no idea why MUIA_Parent belongs to the notify class then
     */
/*    data->mnd_ParentObject = msg->parent;*/
    muiGlobalInfo(obj) = muiGlobalInfo(msg->parent);
    return TRUE;
}

/**************************************************************************
 MUIM_DisconnectParent
**************************************************************************/
IPTR Notify__MUIM_DisconnectParent(struct IClass *cl, Object *obj,
    struct MUIP_DisconnectParent *msg)
{
    //struct MUI_NotifyData *data = INST_DATA(cl, obj);
/*    data->mnd_ParentObject = NULL;*/
#if 0
    /* Some apps (YAM) seem to access this even after disconnection */
    muiGlobalInfo(obj) = NULL;
#endif
    return 0;
}

/**************************************************************************
 MUIM_GetConfigItem
**************************************************************************/
IPTR Notify__MUIM_GetConfigItem(struct IClass *cl, Object *obj,
    struct MUIP_GetConfigItem *msg)
{
    struct MUI_GlobalInfo *info;
    struct MUIP_Configdata_GetULong nmsg;
    struct MUIP_Configdata_GetString smsg;
    Object *config;
    IPTR value;

    info = muiGlobalInfo(obj);
    config = (info != NULL) ? info->mgi_Configdata : NULL;
    if (config == NULL || msg->storage == NULL)
        return FALSE;

    /*
     * Callers expect a number for a numeric setting and a pointer for all
     * others.  The configdata getters also know the builtin defaults, which
     * a plain MUIM_Dataspace_Find does not.
     */
    if (ZuneConfigIsNumeric(msg->id))
    {
        nmsg.MethodID = MUIM_Configdata_GetULong;
        nmsg.id = msg->id;
        *msg->storage = DoMethodA(config, (Msg) &nmsg);
        return TRUE;
    }

    smsg.MethodID = MUIM_Configdata_GetString;
    smsg.id = msg->id;
    value = DoMethodA(config, (Msg) &smsg);
    if (value != 0)
        *msg->storage = value;
    return value != 0;
}


/*
 * Notify is the root of the whole MUI class hierarchy, so every object's
 * OM_NEW/OM_SET/OM_GET chain ends up here via DoSuperMethodA.
 *
 * BOOPSI_DISPATCHER must be used unconditionally: support_classes.c installs
 * this function in cl_Dispatcher.h_SubEntry and metaDispatcher calls it
 * through a pointer typed with __REG__ for A0, A2, and A1. On SAS/C the macro
 * expands to exactly that signature, whereas a plain C function would take
 * all three arguments on the stack and dereference garbage for msg->MethodID.
 */
BOOPSI_DISPATCHER(IPTR, Notify_Dispatcher, cl, obj, msg)
{
    switch (msg->MethodID)
    {
    case OM_NEW:
        return Notify__OM_NEW(cl, obj, (struct opSet *)msg);
    case OM_DISPOSE:
        return Notify__OM_DISPOSE(cl, obj, msg);
    case OM_SET:
        return Notify__OM_SET(cl, obj, (struct opSet *)msg);
    case OM_GET:
        return Notify__OM_GET(cl, obj, (struct opGet *)msg);
    case MUIM_CallHook:
        return Notify__MUIM_CallHook(cl, obj, (APTR) msg);
    case MUIM_Export:
        return TRUE;
    case MUIM_FindUData:
        return Notify__MUIM_FindUData(cl, obj, (APTR) msg);
    case MUIM_GetUData:
        return Notify__MUIM_GetUData(cl, obj, (APTR) msg);
    case MUIM_Import:
        return TRUE;
    case MUIM_KillNotify:
        return Notify__MUIM_KillNotify(cl, obj, (APTR) msg);
    case MUIM_KillNotifyObj:
        return Notify__MUIM_KillNotifyObj(cl, obj, (APTR) msg);
    case MUIM_MultiSet:
        return Notify__MUIM_MultiSet(cl, obj, (APTR) msg);
    case MUIM_NoNotifySet:
        return Notify__MUIM_NoNotifySet(cl, obj, (APTR) msg);
    case MUIM_Notify:
        return Notify__MUIM_Notify(cl, obj, (APTR) msg);
    case MUIM_Set:
        return Notify__MUIM_Set(cl, obj, (APTR) msg);
    case MUIM_SetAsString:
        return Notify__MUIM_SetAsString(cl, obj, (APTR) msg);
    case MUIM_SetUData:
        return Notify__MUIM_SetUData(cl, obj, (APTR) msg);
    case MUIM_SetUDataOnce:
        return Notify__MUIM_SetUData(cl, obj, (APTR) msg);
            /* use Notify_SetUData */
    case MUIM_WriteLong:
        return Notify__MUIM_WriteLong(cl, obj, (APTR) msg);
    case MUIM_WriteString:
        return Notify__MUIM_WriteString(cl, obj, (APTR) msg);
    case MUIM_ConnectParent:
        return Notify__MUIM_ConnectParent(cl, obj, (APTR) msg);
    case MUIM_DisconnectParent:
        return Notify__MUIM_DisconnectParent(cl, obj, (APTR) msg);
    case MUIM_GetConfigItem:
        return Notify__MUIM_GetConfigItem(cl, obj, (APTR) msg);
    }

    return DoSuperMethodA(cl, obj, msg);
}
BOOPSI_DISPATCHER_END

/*
 * Class descriptor.
 */
const struct __MUIBuiltinClass _MUI_Notify_desc =
{
    MUIC_Notify,                /* Class name */
    ROOTCLASS,                  /* super class name */
    sizeof(struct MUI_NotifyData),      /* size of class's own data */
    (void *) Notify_Dispatcher   /* class dispatcher */
};
