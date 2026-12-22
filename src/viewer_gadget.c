/*

************************************************************
**
** Created by: codebench 0.55 (19.10.2017)
**
** Project: AmiMarkdown
**
** File: viewer_gadget.c
**
** Date: 04-01-2021 12:34:17
**
************************************************************

*/

#include "viewer_gadget.h"
#include "debugging_utils.h"

#include <string.h>
#include <strings.h>

#include <exec/semaphores.h>

#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/muimaster.h>
#include <proto/dos.h>

#include "string_utils.h"


typedef struct MarkdownViewerData
{
	STRPTR mvd_filename_s;
	struct Hook *mvd_load_hook_p;

	/* The last page that was shown so that we can tell when it is being reloaded */
	STRPTR mvd_last_url_s;

	/* Restoring the scroll position after a reload */
	BOOL mvd_setup_flag;
	BOOL mvd_restore_handler_added_flag;
	uint32 mvd_restore_top;
	uint32 mvd_restore_ticks;

	/* Set once the scroll position has been restored, after which any change is the user scrolling */
	BOOL mvd_restore_reached_flag;
	struct MUI_InputHandlerNode mvd_restore_handler;
} MarkdownViewerData;


/*
 * The message layout for MUIM_HTMLview_GotoURL
 */
typedef struct
{
	uint32 gu_method_id;
	STRPTR gu_url_s;
	STRPTR gu_target_s;
} GotoURLMessage;


/*
 * After a reload, the page is laid out asynchronously so keep putting the 
 * scroll position back every RESTORE_INTERVAL_MS milliseconds. We stop once it 
 * has stuck for at least RESTORE_MIN_TICKS ticks or after RESTORE_MAX_TICKS ticks.
 */
#define RESTORE_INTERVAL_MS (100)
#define RESTORE_MIN_TICKS (5)
#define RESTORE_MAX_TICKS (30)


/*
 * An image that is being streamed into the HTMLview object.
 *
 * Note that the image load hook is called from HTMLview's own
 * loader process so we only use dos.library calls rather than
 * stdio in here.
 */
typedef struct
{
	BPTR hi_image_p;
} HTMLImage;


/*
 * The directory in which remote images are cached.
 */
static CONST CONST_STRPTR S_CACHE_DIR_S = "T:Earmark/images";


/*
 * The absolute directory of the Markdown file currently being viewed. This is
 * used to resolve relative image paths. It is written from the application
 * process and read from HTMLview's loader process so it is protected by a semaphore.
 */
static STRPTR s_image_dir_s = NULL;
static struct SignalSemaphore s_image_dir_semaphore;



/**********************************/
/******* STATIC PROTOTYPES ********/
/**********************************/


static uint32 MarkdownViewerDispatcher (Class *class_p, Object *object_p, Msg msg_p);


static uint32 MarkdownViewer_New (Class *class_p, Object *object_p, Msg msg_p);


static uint32 MarkdownViewer_Set (Class *class_p, Object *object_p, Msg msg_p);


static uint32 MarkdownViewer_GotoURL (Class *class_p, Object *object_p, Msg msg_p);


static uint32 MarkdownViewer_RestoreScroll (Class *class_p, Object *object_p);


static void StopScrollRestore (MarkdownViewerData *md_p, Object *viewer_p);


static HTMLImage *GetLocalImage (CONST_STRPTR url_s);


static HTMLImage *GetRemoteImage (CONST_STRPTR url_s);


static HTMLImage *OpenImage (CONST_STRPTR path_s);


static void FreeImage (HTMLImage *image_p);


static BOOL DownloadImage (CONST_STRPTR url_s, CONST_STRPTR dest_s);


static STRPTR GetCachedImageFilename (CONST_STRPTR url_s);


static STRPTR QuoteForShell (CONST_STRPTR value_s);


static STRPTR EncodeURLForShell (CONST_STRPTR url_s);


static uint32 HashString (CONST_STRPTR value_s);


static void WriteHex32 (STRPTR out_s, uint32 value);


static STRPTR DecodeURLPath (CONST_STRPTR value_s, BOOL strip_query_flag);


static STRPTR ConvertRelativePath (CONST_STRPTR path_s);


static STRPTR JoinToImageDirectory (CONST_STRPTR relative_path_s);


static STRPTR GetParentDirectoryName (CONST_STRPTR filename_s);


static STRPTR GetLockName (BPTR lock_p);


static BOOL DoesFileExist (CONST_STRPTR path_s);


static BOOL GetOrCreateDirectory (CONST_STRPTR path_s);


/**************************************************/
/**************** PUBLIC FUNCTIONS ****************/
/**************************************************/


struct MUI_CustomClass *InitMarkdownViewerClass (void)
{
	/* Create the new custom class with a call to MUI_CreateCustomClass(). */
	/* Caution: This function returns not a struct IClass, but a		   */
	/* struct MUI_CustomClass which contains a struct IClass to be		 */
	/* used with NewObject() calls.										*/
	/* Note well: MUI creates the dispatcher hook for you, you may		 */
	/* *not* use its h_Data field! If you need custom data, use the		*/
	/* cl_UserData of the IClass structure!								*/

	IExec -> InitSemaphore (&s_image_dir_semaphore);
	s_image_dir_s = NULL;

	return IMUIMaster->MUI_CreateCustomClass (NULL, MUIC_HTMLview, NULL, sizeof (MarkdownViewerData), MarkdownViewerDispatcher);
}


void FreeMarkdownViewerClass (struct MUI_CustomClass *mui_class_p)
{
	IMUIMaster->MUI_DeleteCustomClass (mui_class_p);

	IExec -> ObtainSemaphore (&s_image_dir_semaphore);
	FreeCopiedString (s_image_dir_s);
	s_image_dir_s = NULL;
	IExec -> ReleaseSemaphore (&s_image_dir_semaphore);
}


void SetViewerImageDirectory (CONST_STRPTR markdown_filename_s)
{
	STRPTR dir_s = markdown_filename_s ? GetParentDirectoryName (markdown_filename_s) : NULL;

	DB (KPRINTF ("%s %ld - SetViewerImageDirectory: \"%s\" -> \"%s\"\n", __FILE__, __LINE__,
		markdown_filename_s ? markdown_filename_s : "NULL", dir_s ? dir_s : "NULL"));

	IExec -> ObtainSemaphore (&s_image_dir_semaphore);
	FreeCopiedString (s_image_dir_s);
	s_image_dir_s = dir_s;
	IExec -> ReleaseSemaphore (&s_image_dir_semaphore);
}


/*
 * The image load hook for the HTMLview object. This is called from
 * HTMLview's loader process.
 */
uint32 LoadHtmlImage (struct Hook *hook_p, Object *obj_p, struct HTMLview_LoadMsg *lmsg_p)
{
	uint32 ret = 0;

	switch (lmsg_p -> lm_Type)
	{
		case HTMLview_Open:
			{
				CONST_STRPTR url_s = NULL; // lmsg_p -> lm_Params.lm_Open.URL;
				HTMLImage *image_p = NULL;

				DB (KPRINTF ("%s %ld - LoadHtmlImage: opening \"%s\"\n", __FILE__, __LINE__, url_s ? url_s : "NULL"));

				if (url_s)
					{
						if ((strncasecmp (url_s, "http://", 7) == 0) || (strncasecmp (url_s, "https://", 8) == 0))
							{
								image_p = GetRemoteImage (url_s);
							}
						else
							{
								image_p = GetLocalImage (url_s);
							}

						if (!image_p)
							{
								DB (KPRINTF ("%s %ld - LoadHtmlImage: failed to open \"%s\"\n", __FILE__, __LINE__, url_s));
							}
					}

				lmsg_p -> lm_Userdata = (APTR) image_p;
				ret = (uint32) image_p;
			}
			break;

		case HTMLview_Close:
			{
				HTMLImage *image_p = (HTMLImage *) lmsg_p -> lm_Userdata;

				if (image_p)
					{
						FreeImage (image_p);
						lmsg_p -> lm_Userdata = NULL;
					}
			}
			break;

		case HTMLview_Read:
			{
				HTMLImage *image_p = (HTMLImage *) lmsg_p -> lm_Userdata;

				if (image_p && (image_p -> hi_image_p))
					{
						int32 num_read = 0; // IDOS -> Read (image_p -> hi_image_p, lmsg_p -> lm_Params.lm_Read.Buffer, lmsg_p -> lm_Params.lm_Read.Size);

						ret = (num_read > 0) ? (uint32) num_read : 0;
					}
			}
			break;

		default:
			DB (KPRINTF ("%s %ld - LoadHtmlImage: unknown message type %lu\n", __FILE__, __LINE__, lmsg_p -> lm_Type));
			break;
	}

	return ret;
}


/**********************************/
/**********************************/

static uint32 MarkdownViewerDispatcher (Class *class_p,  Object *object_p, Msg msg_p)
{
	uint32 res;

	switch (msg_p -> MethodID)
		{
			case OM_NEW:
				DB (KPRINTF ("%s %ld - MarkdownViewerDispatcher: New\n", __FILE__, __LINE__));
				res = MarkdownViewer_New (class_p, object_p, msg_p);
				break;

			case OM_SET:
			case OM_UPDATE:
				DB (KPRINTF ("%s %ld - MarkdownViewerDispatcher: Set\n", __FILE__, __LINE__));
				res = MarkdownViewer_Set (class_p, object_p, msg_p);
				break;

			case MUIM_HTMLview_GotoURL:
				res = MarkdownViewer_GotoURL (class_p, object_p, msg_p);
				break;

			case MVM_MDViewer_RestoreScroll:
				res = MarkdownViewer_RestoreScroll (class_p, object_p);
				break;

			case MUIM_Setup:
				res = IIntuition -> IDoSuperMethodA (class_p, object_p, msg_p);

				if (res)
					{
						MarkdownViewerData *md_p = INST_DATA (class_p, object_p);
						md_p -> mvd_setup_flag = TRUE;
					}
				break;

			case MUIM_Cleanup:
				{
					MarkdownViewerData *md_p = INST_DATA (class_p, object_p);

					/* The timer must be removed whilst we still have access to the application */
					StopScrollRestore (md_p, object_p);
					md_p -> mvd_setup_flag = FALSE;

					res = IIntuition -> IDoSuperMethodA (class_p, object_p, msg_p);
				}
				break;

			case OM_DISPOSE:
				{
					MarkdownViewerData *md_p = INST_DATA (class_p, object_p);

					FreeCopiedString (md_p -> mvd_last_url_s);
					md_p -> mvd_last_url_s = NULL;

					res = IIntuition -> IDoSuperMethodA (class_p, object_p, msg_p);
				}
				break;

			default:
				//DB (KPRINTF ("%s %ld - MoleculeInfoDispatcher: %x\n", __FILE__, __LINE__, msg_p -> MethodID));
				res = IIntuition->IDoSuperMethodA (class_p, object_p, msg_p);
				break;
		}

	return res;
}
           

static uint32 MarkdownViewer_New (Class *class_p, Object *object_p, Msg msg_p)
{
	Object *md_viewer_p = (Object *) IIntuition -> IDoSuperMethodA (class_p, object_p, msg_p);


	if (md_viewer_p)
		{
			MarkdownViewerData *md_p = INST_DATA (class_p, md_viewer_p);
			md_p -> mvd_filename_s = NULL;			
			md_p -> mvd_last_url_s = NULL;
			md_p -> mvd_setup_flag = FALSE;
			md_p -> mvd_restore_handler_added_flag = FALSE;
			md_p -> mvd_restore_top = 0;
			md_p -> mvd_restore_ticks = 0;
			md_p -> mvd_restore_reached_flag = FALSE;

			memset (& (md_p -> mvd_restore_handler), 0, sizeof (struct MUI_InputHandlerNode));
			md_p -> mvd_restore_handler.ihn_Object = md_viewer_p;
			md_p -> mvd_restore_handler.ihn_Millis = RESTORE_INTERVAL_MS;
			md_p -> mvd_restore_handler.ihn_Flags = MUIIHNF_TIMER;
			md_p -> mvd_restore_handler.ihn_Method = MVM_MDViewer_RestoreScroll;

			DB (KPRINTF ("%s %ld - MarkdownViewer_New: Adding info obj\n", __FILE__, __LINE__));
		}


	return ((uint32) md_viewer_p);
}


static uint32 MarkdownViewer_Set (Class *class_p, Object *object_p, Msg msg_p)
{
	uint32 retval = IIntuition->IDoSuperMethodA (class_p, object_p, msg_p);
	MarkdownViewerData *md_p = INST_DATA (class_p, object_p);

	if (md_p -> mvd_filename_s)
		{
			DB (KPRINTF ("%s %ld - MarkdownViewer_Set: setting file to \"%s\"\n", __FILE__, __LINE__, md_p -> mvd_filename_s));

			IIntuition -> IDoMethod (object_p, MUIM_HTMLview_GotoURL, md_p -> mvd_filename_s, NULL);
		}
	else
		{
			DB (KPRINTF ("%s %ld - MarkdownViewer_Set: no file\n", __FILE__, __LINE__ ));
		}
		
	return retval;
}





/*
 * Show a page. If it is the page that is already being shown, e.g. a live
 * update, remember where we were scrolled to and go back there once the
 * page has been reloaded.
 */
static uint32 MarkdownViewer_GotoURL (Class *class_p, Object *object_p, Msg msg_p)
{
	MarkdownViewerData *md_p = INST_DATA (class_p, object_p);
	CONST_STRPTR url_s = ((GotoURLMessage *) msg_p) -> gu_url_s;
	const BOOL reload_flag = (url_s != NULL) && (md_p -> mvd_last_url_s != NULL) && (strcmp (url_s, md_p -> mvd_last_url_s) == 0);
	uint32 top = 0;
	BOOL restore_flag = FALSE;
	uint32 res;

	/* Stop any restore from an earlier reload so that it uses the current position */
	StopScrollRestore (md_p, object_p);

	if (reload_flag)
		{
			/* If HTMLview isn't a virtual group, GetAttr fails and we just don't restore */
			if (IIntuition -> GetAttr (MUIA_Virtgroup_Top, object_p, &top) && (top > 0))
				{
					restore_flag = TRUE;
				}
		}
	else
		{
			FreeCopiedString (md_p -> mvd_last_url_s);
			md_p -> mvd_last_url_s = url_s ? EasyCopyToNewString (url_s) : NULL;
		}

	res = IIntuition -> IDoSuperMethodA (class_p, object_p, msg_p);

	if (restore_flag && (md_p -> mvd_setup_flag))
		{
			DB (KPRINTF ("%s %ld - MarkdownViewer_GotoURL: restoring top to %lu after reload\n", __FILE__, __LINE__, top));

			md_p -> mvd_restore_top = top;
			md_p -> mvd_restore_ticks = 0;
			md_p -> mvd_restore_reached_flag = FALSE;

			IIntuition -> IDoMethod (_app (object_p), MUIM_Application_AddInputHandler, & (md_p -> mvd_restore_handler));
			md_p -> mvd_restore_handler_added_flag = TRUE;
		}

	return res;
}


static uint32 MarkdownViewer_RestoreScroll (Class *class_p, Object *object_p)
{
	MarkdownViewerData *md_p = INST_DATA (class_p, object_p);
	uint32 top = 0;

	++ (md_p -> mvd_restore_ticks);

	if (IIntuition -> GetAttr (MUIA_Virtgroup_Top, object_p, &top))
		{
			if (top == md_p -> mvd_restore_top)
				{
					md_p -> mvd_restore_reached_flag = TRUE;

					if (md_p -> mvd_restore_ticks >= RESTORE_MIN_TICKS)
						{
							StopScrollRestore (md_p, object_p);
						}
				}
			else if (md_p -> mvd_restore_reached_flag)
				{
					/* We got there and it has since moved, so the user has scrolled: leave them be */
					StopScrollRestore (md_p, object_p);
				}
			else
				{
					IIntuition -> SetAttrs (object_p, MUIA_Virtgroup_Top, md_p -> mvd_restore_top, TAG_DONE);
				}
		}
	else
		{
			StopScrollRestore (md_p, object_p);
		}

	if ((md_p -> mvd_restore_handler_added_flag) && (md_p -> mvd_restore_ticks >= RESTORE_MAX_TICKS))
		{
			StopScrollRestore (md_p, object_p);
		}

	return 0;
}


static void StopScrollRestore (MarkdownViewerData *md_p, Object *viewer_p)
{
	if (md_p -> mvd_restore_handler_added_flag)
		{
			IIntuition -> IDoMethod (_app (viewer_p), MUIM_Application_RemInputHandler, & (md_p -> mvd_restore_handler));
			md_p -> mvd_restore_handler_added_flag = FALSE;
		}
}


/*
 * Open a local image. The url can be a file:// url, an absolute Amiga path
 * or a path relative to the directory of the Markdown file.
 */
static HTMLImage *GetLocalImage (CONST_STRPTR url_s)
{
	HTMLImage *image_p = NULL;
	CONST_STRPTR path_s = url_s;
	BOOL file_url_flag = FALSE;
	STRPTR decoded_s = NULL;

	if (strncasecmp (path_s, "file://", 7) == 0)
		{
			file_url_flag = TRUE;
			path_s += 7;

			if (strncasecmp (path_s, "localhost/", 10) == 0)
				{
					path_s += 10;
				}
		}

	/*
	 * Absolute paths can come through as "file:///Work:image.png" so
	 * remove any slashes before the volume name.
	 */
	if (strchr (path_s, ':'))
		{
			while (*path_s == '/')
				{
					++ path_s;
				}
		}

	/*
	 * '?' and '#' are valid characters in AmigaDOS filenames so only treat
	 * them as the start of a query or fragment for genuine file:// urls.
	 */
	decoded_s = DecodeURLPath (path_s, file_url_flag);

	if (decoded_s)
		{
			if (strchr (decoded_s, ':'))
				{
					image_p = OpenImage (decoded_s);
				}
			else
				{
					STRPTR relative_path_s = ConvertRelativePath (decoded_s);

					if (relative_path_s)
						{
							STRPTR full_path_s = JoinToImageDirectory (relative_path_s);

							if (full_path_s)
								{
									image_p = OpenImage (full_path_s);
									FreeCopiedString (full_path_s);
								}

							FreeCopiedString (relative_path_s);
						}
				}

			FreeCopiedString (decoded_s);
		}

	return image_p;
}


/*
 * Open a remote image, downloading it into the cache first if
 * it isn't already there.
 */
static HTMLImage *GetRemoteImage (CONST_STRPTR url_s)
{
	HTMLImage *image_p = NULL;
	STRPTR cached_filename_s = GetCachedImageFilename (url_s);

	if (cached_filename_s)
		{
			DB (KPRINTF ("%s %ld - GetRemoteImage: \"%s\" -> \"%s\"\n", __FILE__, __LINE__, url_s, cached_filename_s));

			if (DoesFileExist (cached_filename_s) || DownloadImage (url_s, cached_filename_s))
				{
					image_p = OpenImage (cached_filename_s);
				}

			FreeCopiedString (cached_filename_s);
		}

	return image_p;
}


static HTMLImage *OpenImage (CONST_STRPTR path_s)
{
	HTMLImage *image_p = NULL;
	APTR old_win_p = IDOS -> SetProcWindow ((APTR) -1);		/* no "Please insert volume" requesters */
	BPTR image_handle_p = IDOS -> Open (path_s, MODE_OLDFILE);

	IDOS -> SetProcWindow (old_win_p);

	DB (KPRINTF ("%s %ld - OpenImage: \"%s\" %s\n", __FILE__, __LINE__, path_s, image_handle_p ? "succeeded" : "failed"));

	if (image_handle_p)
		{
			image_p = (HTMLImage *) IExec -> AllocVecTags (sizeof (HTMLImage), TAG_DONE);

			if (image_p)
				{
					image_p -> hi_image_p = image_handle_p;
				}
			else
				{
					IDOS -> Close (image_handle_p);
				}
		}

	return image_p;
}


static void FreeImage (HTMLImage *image_p)
{
	if (image_p -> hi_image_p)
		{
			IDOS -> Close (image_p -> hi_image_p);
		}

	IExec -> FreeVec (image_p);
}


/*
 * Decode any %XX escapes in a url path and optionally drop any query or fragment.
 */
static STRPTR DecodeURLPath (CONST_STRPTR value_s, BOOL strip_query_flag)
{
	STRPTR decoded_s = (STRPTR) IExec -> AllocVecTags (strlen (value_s) + 1, TAG_DONE);

	if (decoded_s)
		{
			STRPTR out_s = decoded_s;
			CONST_STRPTR in_s = value_s;

			while ((*in_s != '\0') && ! (strip_query_flag && ((*in_s == '?') || (*in_s == '#'))))
				{
					char c = *in_s;

					if ((c == '%') && (in_s [1] != '\0') && (in_s [2] != '\0'))
						{
							int hi = -1;
							int lo = -1;
							int i;

							for (i = 1; i <= 2; ++ i)
								{
									char d = in_s [i];
									int v = -1;

									if ((d >= '0') && (d <= '9'))
										{
											v = d - '0';
										}
									else if ((d >= 'a') && (d <= 'f'))
										{
											v = d - 'a' + 10;
										}
									else if ((d >= 'A') && (d <= 'F'))
										{
											v = d - 'A' + 10;
										}

									if (i == 1)
										{
											hi = v;
										}
									else
										{
											lo = v;
										}
								}

							if ((hi >= 0) && (lo >= 0))
								{
									c = (char) ((hi << 4) | lo);
									in_s += 2;
								}
						}

					*out_s = c;
					++ out_s;
					++ in_s;
				}

			*out_s = '\0';
		}

	return decoded_s;
}


/*
 * Convert a url-style relative path into an AmigaDOS one, so
 * "../images/./pic.png" becomes "/images/pic.png". Any leading
 * slashes are dropped as they refer to the url root rather than
 * the parent directory.
 */
static STRPTR ConvertRelativePath (CONST_STRPTR path_s)
{
	STRPTR result_s = (STRPTR) IExec -> AllocVecTags (strlen (path_s) + 1, TAG_DONE);

	if (result_s)
		{
			STRPTR out_s = result_s;
			CONST_STRPTR in_s = path_s;

			while (*in_s != '\0')
				{
					CONST_STRPTR end_s = strchr (in_s, '/');
					const size_t len = end_s ? (size_t) (end_s - in_s) : strlen (in_s);

					if ((len == 2) && (in_s [0] == '.') && (in_s [1] == '.'))
						{
							/* parent directory */
							if ((out_s > result_s) && (* (out_s - 1) != '/'))
								{
									*out_s = '/';
									++ out_s;
								}

							*out_s = '/';
							++ out_s;
						}
					else if ((len > 0) && ! ((len == 1) && (*in_s == '.')))
						{
							if ((out_s > result_s) && (* (out_s - 1) != '/'))
								{
									*out_s = '/';
									++ out_s;
								}

							memcpy (out_s, in_s, len);
							out_s += len;
						}

					in_s += len;

					if (*in_s == '/')
						{
							++ in_s;
						}
				}

			*out_s = '\0';
		}

	return result_s;
}


/*
 * Get the full path of a file relative to the directory of the current
 * Markdown document.
 */
static STRPTR JoinToImageDirectory (CONST_STRPTR relative_path_s)
{
	STRPTR full_path_s = NULL;

	IExec -> ObtainSemaphoreShared (&s_image_dir_semaphore);

	if (s_image_dir_s)
		{
			const size_t size = strlen (s_image_dir_s) + strlen (relative_path_s) + 2;

			full_path_s = (STRPTR) IExec -> AllocVecTags (size, TAG_DONE);

			if (full_path_s)
				{
					strcpy (full_path_s, s_image_dir_s);

					if (! (IDOS -> AddPart (full_path_s, relative_path_s, size)))
						{
							IExec -> FreeVec (full_path_s);
							full_path_s = NULL;
						}
				}
		}
	else
		{
			full_path_s = EasyCopyToNewString (relative_path_s);
		}

	IExec -> ReleaseSemaphore (&s_image_dir_semaphore);

	return full_path_s;
}


/*
 * Get the absolute name of the directory containing the given file.
 */
static STRPTR GetParentDirectoryName (CONST_STRPTR filename_s)
{
	STRPTR dir_s = NULL;
	BPTR file_lock_p = IDOS -> Lock (filename_s, SHARED_LOCK);

	if (file_lock_p)
		{
			BPTR parent_lock_p = IDOS -> ParentDir (file_lock_p);

			if (parent_lock_p)
				{
					dir_s = GetLockName (parent_lock_p);
					IDOS -> UnLock (parent_lock_p);
				}

			IDOS -> UnLock (file_lock_p);
		}

	if (!dir_s)
		{
			/* Fall back to the path as written */
			dir_s = EasyCopyToNewString (filename_s);

			if (dir_s)
				{
					* (IDOS -> PathPart (dir_s)) = '\0';
				}
		}

	return dir_s;
}


static STRPTR GetLockName (BPTR lock_p)
{
	uint32 size = 256;

	while (size <= 65536)
		{
			STRPTR name_s = (STRPTR) IExec -> AllocVecTags (size, TAG_DONE);

			if (!name_s)
				{
					return NULL;
				}

			if (IDOS -> NameFromLock (lock_p, name_s, size))
				{
					return name_s;
				}

			IExec -> FreeVec (name_s);

			if (IDOS -> IoErr () != ERROR_LINE_TOO_LONG)
				{
					return NULL;
				}

			size <<= 1;
		}

	return NULL;
}


static BOOL DoesFileExist (CONST_STRPTR path_s)
{
	BOOL exists_flag = FALSE;
	APTR old_win_p = IDOS -> SetProcWindow ((APTR) -1);
	BPTR lock_p = IDOS -> Lock (path_s, SHARED_LOCK);

	IDOS -> SetProcWindow (old_win_p);

	if (lock_p)
		{
			IDOS -> UnLock (lock_p);
			exists_flag = TRUE;
		}

	return exists_flag;
}


static BOOL GetOrCreateDirectory (CONST_STRPTR path_s)
{
	BOOL success_flag = FALSE;
	struct ExamineData *data_p = IDOS -> ExamineObjectTags (EX_StringNameInput, path_s, TAG_DONE);

	if (data_p)
		{
			if (EXD_IS_DIRECTORY (data_p))
				{
					success_flag = TRUE;
				}

			IDOS -> FreeDosObject (DOS_EXAMINEDATA, data_p);
		}
	else
		{
			BPTR lock_p = IDOS -> CreateDirTree (path_s);

			if (lock_p)
				{
					IDOS -> UnLock (lock_p);
					success_flag = TRUE;
				}
		}

	return success_flag;
}


/*
 * Map a url onto a filename in the image cache, e.g.
 * "http://aminet.net/pics/logo.png?v=2" becomes
 * "T:Earmark/images/1a2b3c4d_logo.png" where the 8 hex digits are a
 * hash of the full url. This keeps distinct urls apart even though
 * AmigaDOS filenames are case-insensitive and unsafe characters are replaced.
 */
static STRPTR GetCachedImageFilename (CONST_STRPTR url_s)
{
	const size_t MAX_NAME_LENGTH = 48;
	CONST_STRPTR name_s = url_s;
	CONST_STRPTR end_s = strpbrk (url_s, "?#");
	CONST_STRPTR c_s;
	STRPTR path_s = NULL;
	size_t name_length;

	/* Use the last path component of the url, without any query or fragment, to keep the name readable */
	if (!end_s)
		{
			end_s = url_s + strlen (url_s);
		}

	for (c_s = url_s; c_s < end_s; ++ c_s)
		{
			if (*c_s == '/')
				{
					name_s = c_s + 1;
				}
		}

	name_length = (size_t) (end_s - name_s);

	/* Keep the end of long names so that any extension is retained */
	if (name_length > MAX_NAME_LENGTH)
		{
			name_s = end_s - MAX_NAME_LENGTH;
			name_length = MAX_NAME_LENGTH;
		}

	path_s = (STRPTR) IExec -> AllocVecTags (strlen (S_CACHE_DIR_S) + 1 + 8 + 1 + name_length + 1, TAG_DONE);

	if (path_s)
		{
			STRPTR out_s;

			strcpy (path_s, S_CACHE_DIR_S);
			out_s = path_s + strlen (path_s);
			*out_s = '/';
			++ out_s;

			WriteHex32 (out_s, HashString (url_s));
			out_s += 8;

			*out_s = '_';
			++ out_s;

			for (c_s = name_s; c_s < end_s; ++ c_s)
				{
					const char c = *c_s;

					if (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9'))
						|| (c == '.') || (c == '-') || (c == '_'))
						{
							*out_s = c;
						}
					else
						{
							*out_s = '_';
						}

					++ out_s;
				}

			*out_s = '\0';
		}

	return path_s;
}


/*
 * 32-bit FNV-1a hash
 */
static uint32 HashString (CONST_STRPTR value_s)
{
	uint32 hash = 2166136261UL;

	for ( ; *value_s != '\0'; ++ value_s)
		{
			hash ^= (uint32) ((unsigned char) *value_s);
			hash *= 16777619UL;
		}

	return hash;
}


/*
 * Write a value as 8 lower-case hex digits. This doesn't add a terminator.
 */
static void WriteHex32 (STRPTR out_s, uint32 value)
{
	static const char HEX_S [] = "0123456789abcdef";
	int i;

	for (i = 7; i >= 0; -- i)
		{
			out_s [i] = HEX_S [value & 0xF];
			value >>= 4;
		}
}


/*
 * Wrap a value in double quotes, escaping it for the AmigaDOS shell.
 */
static STRPTR QuoteForShell (CONST_STRPTR value_s)
{
	STRPTR quoted_s = (STRPTR) IExec -> AllocVecTags ((strlen (value_s) << 1) + 3, TAG_DONE);

	if (quoted_s)
		{
			STRPTR out_s = quoted_s;

			*out_s = '"';
			++ out_s;

			for ( ; *value_s != '\0'; ++ value_s)
				{
					const char c = *value_s;

					if ((c == '\n') || (c == '\r'))
						{
							continue;
						}

					if ((c == '"') || (c == '*'))
						{
							*out_s = '*';
							++ out_s;
						}

					*out_s = c;
					++ out_s;
				}

			*out_s = '"';
			++ out_s;
			*out_s = '\0';
		}

	return quoted_s;
}


/*
 * Make a url safe to pass on an AmigaDOS command line. Any character that
 * isn't a plain url character, including the shell's special characters
 * such as ` $ * " and spaces, is percent-encoded and the result is
 * wrapped in double quotes.
 */
static STRPTR EncodeURLForShell (CONST_STRPTR url_s)
{
	STRPTR encoded_s = (STRPTR) IExec -> AllocVecTags ((strlen (url_s) * 3) + 3, TAG_DONE);

	if (encoded_s)
		{
			static const char HEX_S [] = "0123456789ABCDEF";
			CONST_STRPTR SAFE_CHARS_S = "-._~:/?#[]@!&'()+,;=%";
			STRPTR out_s = encoded_s;

			*out_s = '"';
			++ out_s;

			for ( ; *url_s != '\0'; ++ url_s)
				{
					const unsigned char c = (unsigned char) *url_s;

					if (((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9'))
						|| (strchr (SAFE_CHARS_S, c) != NULL))
						{
							*out_s = (char) c;
							++ out_s;
						}
					else
						{
							out_s [0] = '%';
							out_s [1] = HEX_S [c >> 4];
							out_s [2] = HEX_S [c & 0xF];
							out_s += 3;
						}
				}

			*out_s = '"';
			++ out_s;
			*out_s = '\0';
		}

	return encoded_s;
}


static BOOL DownloadImage (CONST_STRPTR url_s, CONST_STRPTR dest_s)
{
	BOOL success_flag = FALSE;

	if (GetOrCreateDirectory (S_CACHE_DIR_S))
		{
			/*
			 * Download to a temporary file unique to this process and then rename it
			 * into place so that other loaders never see a partially-downloaded image.
			 */
			char suffix_s [10];
			STRPTR temp_s;

			suffix_s [0] = '.';
			WriteHex32 (suffix_s + 1, (uint32) IExec -> FindTask (NULL));
			suffix_s [9] = '\0';

			temp_s = ConcatenateVarargsStrings (dest_s, suffix_s, NULL);

			if (temp_s)
				{
					STRPTR safe_url_s = EncodeURLForShell (url_s);

					if (safe_url_s)
						{
							STRPTR quoted_temp_s = QuoteForShell (temp_s);

							if (quoted_temp_s)
								{
									STRPTR command_s = ConcatenateVarargsStrings ("curl -s -f -L -g --connect-timeout 10 --max-time 30 -o ", quoted_temp_s, " ", safe_url_s, NULL);

									if (command_s)
										{
											int32 ret;

											DB (KPRINTF ("%s %ld - DownloadImage: running \"%s\"\n", __FILE__, __LINE__, command_s));

											ret = IDOS -> SystemTags (command_s,
												NP_Name, "Earmark Image Downloader",
												NP_StackSize, 102392,
												SYS_Asynch, FALSE,
												TAG_DONE);

											DB (KPRINTF ("%s %ld - DownloadImage: \"%s\" returned %ld\n", __FILE__, __LINE__, command_s, ret));

											if ((ret == 0) && DoesFileExist (temp_s))
												{
													if (IDOS -> Rename (temp_s, dest_s))
														{
															success_flag = TRUE;
														}
													else
														{
															/* Another loader may have finished downloading the same image first */
															IDOS -> Delete (temp_s);
															success_flag = DoesFileExist (dest_s);
														}
												}
											else
												{
													/* Don't leave a partial download in the cache */
													IDOS -> Delete (temp_s);
												}

											FreeCopiedString (command_s);
										}

									FreeCopiedString (quoted_temp_s);
								}

							FreeCopiedString (safe_url_s);
						}

					FreeCopiedString (temp_s);
				}
		}
	else
		{
			DB (KPRINTF ("%s %ld - DownloadImage: failed to create \"%s\"\n", __FILE__, __LINE__, S_CACHE_DIR_S));
		}

	return success_flag;
}
