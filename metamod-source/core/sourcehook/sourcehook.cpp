/* ======== SourceHook ========
* vim: set ts=4 sw=4 tw=99 noet:
* Copyright (C) 2004-2010 Metamod:Source Development Team
* No warranties of any kind
*
* License: zlib/libpng
*
* Author(s): Pavol "PM OnoTo" Marko
* Contributors: Scott "Damaged Soul" Ehlert
* ============================
*/

/**
 * @file sourcehook.cpp
 * @brief Contains the implementation of the SourceHook API
*/

#if defined __GNUC__
#include <stdint.h>
#endif

#include "sourcehook_impl.h"

namespace SourceHook
{
	template<>
	int HashFunction<int>(const int & k)
	{
		return k;
	}
	template<>
	int Compare<int>(const int & k1, const int & k2)
	{
		if (k1 == k2)
			return 0;
		if (k1 > k2)
			return 1;
		if (k1 < k2)
			return -1;
		return 0;
	}

	namespace Impl
	{
		// Log level
		SH_LOG sh_log_level = SH_LOG::NONE;

		//////////////////////////////////////////////////////////////////////////
		// CVfnPtrList
		//////////////////////////////////////////////////////////////////////////

		CVfnPtr *CVfnPtrList::GetVfnPtr(void *vfnptr)
		{
			iterator iter = find(vfnptr);
			if (iter == end())
			{
				// No vfnptr info object found
				// --> create a new one
				CVfnPtr newVfnPtr(vfnptr);
				if (newVfnPtr.Init())
				{
					push_back(newVfnPtr);

					return &(back());
				}
				else
				{
					// Initialization failed.
					return NULL;
				}
			}
			else
			{
				return &(*iter);
			}
		}

		//////////////////////////////////////////////////////////////////////////
		// CSourceHookImpl
		//////////////////////////////////////////////////////////////////////////
		

		CSourceHookImpl::CSourceHookImpl(DebugLogFunc logfunc)
			: m_OwnerThread(std::this_thread::get_id()), m_LogFunc(logfunc)
		{
		}
		CSourceHookImpl::~CSourceHookImpl()
		{
			m_ShuttingDown = true;
			CompleteShutdown();
			ResolvePendingUnloads(true);
		}

		int CSourceHookImpl::GetIfaceVersion()
		{
			return SH_IFACE_VERSION;
		}

		int CSourceHookImpl::GetImplVersion()
		{
			return SH_IMPL_VERSION;
		}

		int CSourceHookImpl::AddHook(Plugin plug, AddHookMode mode, void *iface, int thisptr_offs, HookManagerPubFunc myHookMan,
			ISHDelegate *handler, bool post)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			if (mode != Hook_Normal && mode != Hook_VP && mode != Hook_DVP)
				return 0;

			// Get info about hook manager
			CHookManager hookManager(plug, myHookMan);
			if (!hookManager)
				return 0;

			void *adjustediface = NULL;
			void **cur_vtptr = NULL;
			void *cur_vfnptr = NULL;

			// find vfnptr
			switch (mode)
			{
			case Hook_Normal:
				adjustediface = reinterpret_cast<void*>(reinterpret_cast<char*>(iface) + thisptr_offs);

				cur_vtptr = *reinterpret_cast<void***>(
					reinterpret_cast<char*>(adjustediface) + hookManager.GetVtblOffs());
				cur_vfnptr = reinterpret_cast<void*>(cur_vtptr + hookManager.GetVtblIdx());
				break;

			case Hook_VP:

				adjustediface = reinterpret_cast<void*>(reinterpret_cast<char*>(iface) + thisptr_offs);

				cur_vtptr = *reinterpret_cast<void***>(
					reinterpret_cast<char*>(adjustediface) + hookManager.GetVtblOffs());
				cur_vfnptr = reinterpret_cast<void*>(cur_vtptr + hookManager.GetVtblIdx());

				adjustediface = NULL;
				break;

			case Hook_DVP:
				adjustediface = NULL;

				cur_vtptr = reinterpret_cast<void**>(iface);
				cur_vfnptr = cur_vtptr + hookManager.GetVtblIdx();

				break;
			}

			CVfnPtr *vfnPtr = m_VfnPtrs.GetVfnPtr(cur_vfnptr);
			if (!vfnPtr)
			{
				// Could not create the vfnptr info object.
				// This could be because a thunk generation on GCC
				// has failed. See sourcehook_impl_cvfnptr.cpp
				// for details.
				return false;
			}

			CHookManager *manager = m_HookManList.GetHookMan(hookManager);
			m_HookManagerOwners[manager] = plug;
			vfnPtr->AddHookMan(manager);
			m_LiveSlots[cur_vfnptr] = vfnPtr;
			CIface &ifaceinst = vfnPtr->GetIface(adjustediface);

			// Add the hook
			CHook hook(plug, thisptr_offs, handler, 

				m_HookIDMan.New(hookManager.GetProto(), hookManager.GetVtblOffs(), hookManager.GetVtblIdx(),
					cur_vfnptr, adjustediface, plug, thisptr_offs, handler, post)

				);

			if (post)
				ifaceinst.GetPostHookList().push_back(hook);
			else
				ifaceinst.GetPreHookList().push_back(hook);

			return hook.GetID();
		}

		bool CSourceHookImpl::RemoveHook(Plugin plug, void *iface, int thisptr_offs, HookManagerPubFunc myHookMan,
			ISHDelegate *handler, bool post)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			// Get info about hook manager and compute adjustediface
			CHookManager tmpHookMan(plug, myHookMan);

			void *adjustediface = reinterpret_cast<void*>(reinterpret_cast<char*>(iface)+thisptr_offs);

			// Loop through all hooks and remove those which match:
			//  hookman, vfnptr, iface, plug, adjusted iface, this ptr offs, handler, post
			CVector<int> removehooks;
			m_HookIDMan.FindAllHooks(removehooks, tmpHookMan.GetProto(), tmpHookMan.GetVtblOffs(), tmpHookMan.GetVtblIdx(),
				adjustediface, plug, thisptr_offs, handler, post);

			if (removehooks.empty())
				return false;

			bool status = false;

			for (CVector<int>::iterator iter = removehooks.begin(); iter != removehooks.end(); ++iter)
			{
				if (RemoveHookByID(*iter))
					status = true;
			}
			return status; 
		}

		bool CSourceHookImpl::RemoveHookByID(int hookid)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			const CHookIDManager::Entry *hentry;

			hentry = m_HookIDMan.QueryHook(hookid);
			if (!hentry)
			{
				// hookid doesn't exist !
				return false;
			}

			// find vfnptr
			List<CVfnPtr>::iterator vfnptr_iter = m_VfnPtrs.find(hentry->vfnptr);
			if (vfnptr_iter == m_VfnPtrs.end())
				return false;

			// find iface
			List<CIface>::iterator iface_iter = vfnptr_iter->GetIfaceList().find(hentry->adjustediface);
			if (iface_iter == vfnptr_iter->GetIfaceList().end())
				return false;

			// find hook
			List<CHook> &hooks = hentry->post ? iface_iter->GetPostHookList() : iface_iter->GetPreHookList();
			List<CHook>::iterator hook_iter = hooks.find(hookid);
			if (hook_iter == hooks.end())
				return false;

			ISHDelegate *handler = hook_iter->GetHandler();
			if (HasActiveContexts())
				m_RetiredHandlers.push_back(handler);
			else
				handler->DeleteThis();

			// Iterator movage!
			List<CHook>::iterator oldhookiter = hook_iter;
			hook_iter = hooks.erase(hook_iter);

			for (auto &entry : m_ContextStacks)
			{
				for (auto &context : entry.second)
					context.HookRemoved(oldhookiter, hook_iter);
			}

			if (iface_iter->GetPreHookList().empty() && iface_iter->GetPostHookList().empty())
			{
				// -> Kill all contexts that use it!
				for (auto &entry : m_ContextStacks)
				{
					for (auto &context : entry.second)
						context.IfaceRemoved(&(*iface_iter));
				}

				// There are no hooks on this iface anymore...
				iface_iter = vfnptr_iter->GetIfaceList().erase(iface_iter);

				if (vfnptr_iter->GetIfaceList().empty())
				{
					// No ifaces at all -> Deactivate the hook

					RevertAndRemoveVfnPtr(vfnptr_iter);
				}
			}

			m_HookIDMan.Remove(hookid);
			return true;
		}

		List<CVfnPtr>::iterator CSourceHookImpl::RevertAndRemoveVfnPtr(List<CVfnPtr>::iterator vfnptr_iter)
		{
			CVfnPtr &slot = *vfnptr_iter;
			for (auto &entry : m_ContextStacks)
			{
				for (auto &context : entry.second)
					context.VfnPtrRemoved(&slot);
			}

			// A wrapper may still call an original thunk it obtained during setup.
			if (ICleanupTask *task = slot.GetCleanupTask())
			{
				if (HasActiveContexts())
					m_RetiredTasks.push_back(task);
				else
					task->CleanupAndDeleteThis();
			}

			slot.Revert();
			m_LiveSlots.erase(slot.GetPtr());
			return m_VfnPtrs.erase(vfnptr_iter);
		}

		CHookContext *CSourceHookImpl::CurrentContext()
		{
			auto entry = m_ContextStacks.find(std::this_thread::get_id());
			if (entry == m_ContextStacks.end() || entry->second.empty())
				return NULL;
			return &entry->second.front();
		}

		bool CSourceHookImpl::HasActiveContexts()
		{
			for (auto &entry : m_ContextStacks)
			{
				if (!entry.second.empty())
					return true;
			}
			return false;
		}

		void CSourceHookImpl::CollectRetiredHooks()
		{
			if (std::this_thread::get_id() != m_OwnerThread)
				return;

			std::vector<ISHDelegate *> handlers;
			std::vector<ICleanupTask *> tasks;
			{
				std::lock_guard<std::recursive_mutex> lock(m_Mutex);
				if (HasActiveContexts())
					return;
				handlers.swap(m_RetiredHandlers);
				tasks.swap(m_RetiredTasks);
				// The original thunk allocator is shared with hook registration.
				for (ICleanupTask *task : tasks)
					task->CleanupAndDeleteThis();
			}
			for (ISHDelegate *handler : handlers)
				handler->DeleteThis();
		}

		void CSourceHookImpl::SetRes(META_RES res)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			if (context && context->pCurRes)
				*context->pCurRes = res;
		}

		META_RES CSourceHookImpl::GetPrevRes()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			return context && context->pPrevRes ? *context->pPrevRes : MRES_IGNORED;
		}

		META_RES CSourceHookImpl::GetStatus()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			return context && context->pStatus ? *context->pStatus : MRES_IGNORED;
		}

		const void *CSourceHookImpl::GetOrigRet()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			return context ? context->pOrigRet : NULL;
		}

		const void *CSourceHookImpl::GetOverrideRet()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			return context && context->pStatus && *context->pStatus >= MRES_OVERRIDE ? context->pOverrideRet : NULL;
		}

		void *CSourceHookImpl::GetIfacePtr()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			if (context && context->m_State >= CHookContext::State_Recall_Pre &&
				context->m_State <= CHookContext::State_Recall_PostVP)
				return m_ContextStacks.at(std::this_thread::get_id()).second().pIfacePtr;
			return context ? context->pIfacePtr : NULL;
		}

		void *CSourceHookImpl::GetOverrideRetPtr()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext *context = CurrentContext();
			return context ? context->pOverrideRet : NULL;
		}

		void CSourceHookImpl::UnloadPlugin(Plugin plug, UnloadListener *listener)
		{
			std::unique_lock<std::recursive_mutex> lock(m_Mutex);
			// 1) Remove all hooks by this plugin

			CVector<int> removehooks;
			m_HookIDMan.FindAllHooks(removehooks, plug);

			for (CVector<int>::iterator iter = removehooks.begin(); iter != removehooks.end(); ++iter)
				RemoveHookByID(*iter);

			// 2) Remove all hook managers
			for (CHookManList::iterator iter = m_HookManList.begin(); iter != m_HookManList.end(); )
			{
				if (iter->GetOwnerPlugin() == plug)
					iter = RemoveHookManager(iter);
				else
					++iter;
			}

			if (HasActiveContexts() || std::this_thread::get_id() != m_OwnerThread ||
				m_WorkerHookManagers.count(plug) != 0)
			{
				m_PendingUnloads.push_back(new PendingUnload(listener, plug));
				return;
			}
			lock.unlock();
			CollectRetiredHooks();
			listener->ReadyToUnload(plug);
		}

		CHookManList::iterator CSourceHookImpl::RemoveHookManager(CHookManList::iterator hookman_iter)
		{
			// 2) Remove it
			for (CVfnPtrList::iterator vfnptr_iter = m_VfnPtrs.begin();
				vfnptr_iter != m_VfnPtrs.end();)
			{
				if (!vfnptr_iter->HookManRemoved(&(*hookman_iter)))
				{
					// This vfnptr has no more hook managers
					// and asks to be removed.

					m_HookIDMan.RemoveAll(vfnptr_iter->GetPtr());

					vfnptr_iter = RevertAndRemoveVfnPtr(vfnptr_iter);
				}
				else
				{
					++vfnptr_iter;
				}
			}

			return m_HookManList.erase(hookman_iter);
		}

		void CSourceHookImpl::RemoveHookManager(Plugin plug, HookManagerPubFunc pubFunc)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			// Find the hook manager
			CHookManList::iterator hookman_iter = m_HookManList.find(CHookManager::Descriptor(plug, pubFunc));

			if (hookman_iter != m_HookManList.end())
			{
				RemoveHookManager(hookman_iter);
			}
		}

		void CSourceHookImpl::SetIgnoreHooks(void *vfnptr)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext ctx;
			ctx.m_State = CHookContext::State_Ignore;
			ctx.m_TargetSlot = vfnptr;
			m_ContextStacks[std::this_thread::get_id()].push(ctx);
		}

		void CSourceHookImpl::ResetIgnoreHooks(void *vfnptr)
		{
			CHookContext *context;
			{
				std::lock_guard<std::recursive_mutex> lock(m_Mutex);
				context = CurrentContext();
				if (!context || context->m_TargetSlot != vfnptr ||
					(context->m_State != CHookContext::State_Ignore && context->m_State != CHookContext::State_IgnoreConsumed))
					return;
			}
			EndContext(context);
		}

		void *CSourceHookImpl::GetOrigVfnPtrEntry(void *vfnptr)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			auto slot = m_LiveSlots.find(vfnptr);
			return slot != m_LiveSlots.end() ? slot->second->GetOrigEntry() : NULL;
		}

		void CSourceHookImpl::DoRecall()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CHookContext newCtx;
			CHookContext *context = CurrentContext();
			if (!context || !context->pCurRes || !context->pStatus || !context->pPrevRes)
				return;
			CHookContext &curCtx = *context;


			newCtx.m_State = curCtx.m_State + (CHookContext::State_Recall_Pre - CHookContext::State_Pre);
			if (newCtx.m_State == CHookContext::State_Recall_Post || newCtx.m_State == CHookContext::State_Recall_PostVP)
			{
				// Also save orig ret
				newCtx.pOrigRet = curCtx.pOrigRet;
			}

			// The hookfunc usually does this, but it won't have a chance to see it, 
			// so for recalls, we update status here if it's required
			if (*curCtx.pCurRes > *curCtx.pStatus) 
				*curCtx.pStatus = *curCtx.pCurRes;

			newCtx.m_TargetSlot = curCtx.m_TargetSlot;
			newCtx.pThisPtr = curCtx.pThisPtr;
			newCtx.pStatus = curCtx.pStatus;
			newCtx.pOverrideRet = curCtx.pOverrideRet;
			newCtx.pPrevRes = curCtx.pPrevRes;
			newCtx.m_Iter = curCtx.m_Iter;

			// Take this with us!
			newCtx.pCurRes = curCtx.pCurRes;

			m_ContextStacks.at(std::this_thread::get_id()).push(newCtx);
			curCtx.m_State = CHookContext::State_Dead;
		}

		IHookContext *CSourceHookImpl::SetupHookLoop(IHookManagerInfo *hi, void *vfnptr, void *thisptr, void **origCallAddr, META_RES *statusPtr,
			META_RES *prevResPtr, META_RES *curResPtr, const void *origRetPtr, void *overrideRetPtr)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			SH_DEBUG_LOG(VERBOSE, "CSourceHookImpl(%p)::SetupHookLoop\n"
			"- hi %p\n"
			"- vfnptr %p\n"
			"- thisptr %p\n"
			"- origCallAddr %p\n"
			"- statusPtr  %p\n"
			"- prevResPtr %p\n"
			"- curResPtr %p\n"
			"- origRetPtr %p\n"
			"- overrideRetPtr %p",
			(void*)this, (void*)hi, (void*)vfnptr, (void*)thisptr, (void*)origCallAddr, (void*)statusPtr, (void*)prevResPtr, (void*)curResPtr, (void*)origRetPtr, (void*)overrideRetPtr);

			CHookContext *pCtx = NULL;
			const auto thread = std::this_thread::get_id();
			HookContextStack &stack = m_ContextStacks[thread];
			CHookContext *oldctx = stack.empty() ? NULL : &stack.front();
			if (oldctx)
			{
				// SH_CALL
				if (oldctx->m_State == CHookContext::State_Ignore && oldctx->m_TargetSlot == vfnptr)
				{
					// ResetIgnoreHooks owns this marker, even if a nested call targets the same slot.
					oldctx->m_State = CHookContext::State_IgnoreConsumed;
					CHookContext call;
					call.m_State = CHookContext::State_Dead;
					stack.push(call);
					pCtx = &stack.front();
					*statusPtr = MRES_IGNORED;
				}
				// Recall
				else if (oldctx->m_State >= CHookContext::State_Recall_Pre &&
					oldctx->m_State <= CHookContext::State_Recall_PostVP &&
					oldctx->m_TargetSlot == vfnptr && oldctx->pThisPtr == thisptr)
				{
					pCtx = oldctx;

					*statusPtr = *(oldctx->pStatus);
					*prevResPtr = *(oldctx->pPrevRes);

					pCtx->m_Iter = oldctx->m_Iter;

					// Only have possibility of calling the orig func in pre recall mode
					pCtx->m_CallOrig = (oldctx->m_State == CHookContext::State_Recall_Pre || 
						oldctx->m_State == CHookContext::State_Recall_PreVP);

					overrideRetPtr = pCtx->pOverrideRet;

					// When the status is low so there's no override return value and we're in a post recall,
					// give it the orig return value as override return value.
					if (pCtx->m_State == CHookContext::State_Recall_Post ||
						pCtx->m_State == CHookContext::State_Recall_PostVP)
					{
						origRetPtr = oldctx->pOrigRet;
						if (*statusPtr < MRES_OVERRIDE)
							overrideRetPtr = const_cast<void*>(pCtx->pOrigRet);
					}
				}
			}
			if (!pCtx)
			{
				pCtx = stack.make_next();
				*pCtx = CHookContext();
			}

			pCtx->m_Owner = this;
			pCtx->m_TargetSlot = vfnptr;
			pCtx->pIface = NULL;
			pCtx->pVfnPtr = NULL;

			// A wrapper already entered before a slot was restored can arrive with a stale hi.
			auto slot = m_LiveSlots.find(vfnptr);
			if (slot == m_LiveSlots.end())
			{
				pCtx->m_State = CHookContext::State_Dead;
				*origCallAddr = *static_cast<void **>(vfnptr);
			}
			else
			{
				pCtx->pVfnPtr = slot->second;
				*origCallAddr = pCtx->pVfnPtr->GetOrigCallAddr();
				pCtx->pIface = pCtx->pVfnPtr->FindIface(thisptr);
			}
			if (thread != m_OwnerThread)
			{
				auto owner = m_HookManagerOwners.find(hi);
				if (owner != m_HookManagerOwners.end())
					m_WorkerHookManagers.insert(owner->second);
				else if (pCtx->pVfnPtr && pCtx->pVfnPtr->GetActiveHookManager())
					m_WorkerHookManagers.insert(pCtx->pVfnPtr->GetActiveHookManager()->GetOwnerPlugin());
			}

			pCtx->pStatus = statusPtr;
			pCtx->pPrevRes = prevResPtr;
			pCtx->pCurRes = curResPtr;
			pCtx->pThisPtr = thisptr;
			pCtx->pOverrideRet = overrideRetPtr;
			pCtx->pOrigRet = origRetPtr;

			return pCtx;
		}

		void CSourceHookImpl::ResolvePendingUnloads(bool force)
		{
			if (std::this_thread::get_id() != m_OwnerThread)
				return;

			CollectRetiredHooks();
			std::vector<PendingUnload *> ready;
			{
				std::lock_guard<std::recursive_mutex> lock(m_Mutex);
				if (HasActiveContexts())
					return;

				for (auto iter = m_PendingUnloads.begin(); iter != m_PendingUnloads.end(); )
				{
					PendingUnload *unload = *iter;
					if (!m_ShuttingDown && m_WorkerHookManagers.count(unload->plugin()) != 0)
					{
						// The legacy wrapper can execute in its DLL after EndContext returns.
						// A different thread cannot establish that the worker has returned.
						++iter;
					}
					else if (!force && !unload->deactivated())
					{
						unload->deactivate();
						++iter;
					}
					else
					{
						ready.push_back(unload);
						iter = m_PendingUnloads.erase(iter);
					}
				}
			}

			for (PendingUnload *unload : ready)
			{
				unload->listener()->ReadyToUnload(unload->plugin());
				delete unload;
			}
		}

		void CSourceHookImpl::EndContext(IHookContext *pCtx)
		{
			const auto thread = std::this_thread::get_id();
			bool resolveUnloads;
			{
				std::lock_guard<std::recursive_mutex> lock(m_Mutex);
				auto entry = m_ContextStacks.find(thread);
				if (entry == m_ContextStacks.end() || entry->second.empty() || &entry->second.front() != pCtx)
				{
					SH_ASSERT(false, ("EndContext does not match the calling thread's active hook"));
					return;
				}

				entry->second.pop();
				if (thread != m_OwnerThread && entry->second.empty())
					m_ContextStacks.erase(entry);
				resolveUnloads = thread == m_OwnerThread &&
					(!m_PendingUnloads.empty() || !m_RetiredHandlers.empty() || !m_RetiredTasks.empty()) &&
					!HasActiveContexts();
			}
			if (resolveUnloads)
				ResolvePendingUnloads();
		}

		void CSourceHookImpl::LogDebug(const char *format, ...)
		{
			va_list args;
			va_start(args, format);
			m_LogFunc(format, args);
			va_end(args);
		}

		void CSourceHookImpl::CompleteShutdown()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CVector<int> removehooks;
			m_HookIDMan.FindAllHooks(removehooks);

			for (CVector<int>::iterator iter = removehooks.begin(); iter != removehooks.end(); ++iter)
				RemoveHookByID(*iter);
		}

		void CSourceHookImpl::PausePlugin(Plugin plug)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CVector<int> pausehooks;
			m_HookIDMan.FindAllHooks(pausehooks, plug);

			for (CVector<int>::iterator iter = pausehooks.begin(); iter != pausehooks.end(); ++iter)
				PauseHookByID(*iter);
		}

		void CSourceHookImpl::UnpausePlugin(Plugin plug)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			CVector<int> unpausehooks;
			m_HookIDMan.FindAllHooks(unpausehooks, plug);

			for (CVector<int>::iterator iter = unpausehooks.begin(); iter != unpausehooks.end(); ++iter)
				UnpauseHookByID(*iter);
		}

		bool CSourceHookImpl::PauseHookByID(int hookid)
		{
			return SetHookPaused(hookid, true);
		}

		bool CSourceHookImpl::UnpauseHookByID(int hookid)
		{
			return SetHookPaused(hookid, false);
		}

		bool CSourceHookImpl::SetHookPaused(int hookid, bool paused)
		{
			std::lock_guard<std::recursive_mutex> lock(m_Mutex);
			const CHookIDManager::Entry *hentry;

			hentry = m_HookIDMan.QueryHook(hookid);
			if (!hentry)
			{
				// hookid doesn't exist !
				return false;
			}

			// find vfnptr
			List<CVfnPtr>::iterator vfnptr_iter = m_VfnPtrs.find(hentry->vfnptr);
			if (vfnptr_iter == m_VfnPtrs.end())
				return false;

			// find iface
			List<CIface>::iterator iface_iter = vfnptr_iter->GetIfaceList().find(hentry->adjustediface);
			if (iface_iter == vfnptr_iter->GetIfaceList().end())
				return false;

			// find hook
			List<CHook> &hooks = hentry->post ? iface_iter->GetPostHookList() : iface_iter->GetPreHookList();
			List<CHook>::iterator hook_iter = hooks.find(hookid);
			if (hook_iter == hooks.end())
				return false;

			hook_iter->SetPaused(paused);
			return true;
		}

		//////////////////////////////////////////////////////////////////////////
		// CHookContext
		//////////////////////////////////////////////////////////////////////////
		ISHDelegate *CHookContext::GetNext()
		{
			std::lock_guard<std::recursive_mutex> lock(m_Owner->m_Mutex);
			SH_DEBUG_LOG(VERBOSE, "CHookContext(%p)::GetNext\n- m_State %d\n",(void*)this, m_State);

			CIface *pVPIface;
			switch (m_State)
			{
			case State_Dead:
				return NULL;

			case State_Born:
				m_Iter = List<CHook>::iterator();
				m_State = State_Pre;

				// fall-through
			case State_Recall_Pre:
				m_State = State_Pre;
			case State_Pre:
				if (pIface)
				{
					if (!m_Iter)
						m_Iter = pIface->GetPreHookList().begin();
					else
						++m_Iter;
					SkipPaused(m_Iter, pIface->GetPreHookList());

					if (m_Iter != pIface->GetPreHookList().end())
					{
						pIfacePtr = reinterpret_cast<void*>(reinterpret_cast<char*>(pThisPtr) - m_Iter->GetThisPointerOffset());
						return m_Iter->GetHandler();
					}
				}

				// end of normal hooks -> VP
				
				m_State = State_PreVP;
				m_Iter = List<CHook>::iterator();

				// fall-through
			case State_Recall_PreVP:
				m_State = State_PreVP;
			case State_PreVP:
				pVPIface = pVfnPtr->FindIface(NULL);
				if (pVPIface)
				{
					if (!m_Iter)
						m_Iter = pVPIface->GetPreHookList().begin();
					else
						++m_Iter;
					SkipPaused(m_Iter, pVPIface->GetPreHookList());

					if (m_Iter != pVPIface->GetPreHookList())
					{
						pIfacePtr = reinterpret_cast<void*>(reinterpret_cast<char*>(pThisPtr) - m_Iter->GetThisPointerOffset());
						return m_Iter->GetHandler();
					}
				}

				// end VP hooks -> orig call

				m_State = State_OrigCall;
				SH_DEBUG_LOG(VERBOSE, "CHookContext(%p)::GetNext\n- No more PRE handler!\n",(void*)this);
				return NULL;
				
			case State_OrigCall:
				m_Iter = List<CHook>::iterator();
				m_State = State_Post;

				// fall-through
			case State_Post:
				if (pIface)
				{
					if (!m_Iter)
						m_Iter = pIface->GetPostHookList().begin();
					else
						++m_Iter;
					SkipPaused(m_Iter, pIface->GetPostHookList());

					if (m_Iter != pIface->GetPostHookList().end())
					{
						pIfacePtr = reinterpret_cast<void*>(reinterpret_cast<char*>(pThisPtr) - m_Iter->GetThisPointerOffset());
						return m_Iter->GetHandler();
					}
				}
				// end of normal hooks -> VP

				m_State = State_PostVP;
				m_Iter = List<CHook>::iterator();

				// fall-through
			case State_PostVP:
				pVPIface = pVfnPtr->FindIface(NULL);
				if (pVPIface)
				{
					if (!m_Iter)
						m_Iter = pVPIface->GetPostHookList().begin();
					else
						++m_Iter;
					SkipPaused(m_Iter, pVPIface->GetPostHookList());

					if (m_Iter != pVPIface->GetPostHookList())
					{
						pIfacePtr = reinterpret_cast<void*>(reinterpret_cast<char*>(pThisPtr) - m_Iter->GetThisPointerOffset());
						return m_Iter->GetHandler();
					}
				}

				// end VP hooks -> done

				m_State = State_Dead;
				SH_DEBUG_LOG(VERBOSE, "CHookContext(%p)::GetNext\n- No more POST handler!\n",(void*)this);
				return NULL;

			case State_Recall_Post:
				// Skip pre hooks _and_ orig call
				m_State = State_Post;
				return NULL;

			case State_Recall_PostVP:
				// Skip pre hooks _and_ orig call
				m_State = State_PostVP;
				return NULL;
			}
			SH_DEBUG_LOG(VERBOSE, "CHookContext(%p)::GetNext\n- Unknown state we fell through!\n",(void*)this);
			return NULL;
		}

		void *CHookContext::GetOverrideRetPtr()
		{
			return pOverrideRet;
		}

		const void *CHookContext::GetOrigRetPtr()
		{
			return pOrigRet;
		}

		bool CHookContext::ShouldCallOrig()
		{
			return m_CallOrig;
		}

		void CHookContext::HookRemoved(List<CHook>::iterator oldhookiter, List<CHook>::iterator nexthookiter)
		{
			if (m_Iter == oldhookiter)
			{
				m_Iter = nexthookiter;
				--m_Iter;
			}
		}

		void CHookContext::IfaceRemoved(CIface *iface)
		{
			if (pIface == iface)
				pIface = NULL;
		}

		void CHookContext::VfnPtrRemoved(CVfnPtr *vfnptr)
		{
			if (pVfnPtr == vfnptr)
			{
				// Don't set pVfnPtr = NULL here!
				// It may be used still.
				// RevertAndRemoveVfnPtr uses it to find the hook context
				// to which to attach the cleanup task of the vfnptr.

				//pVfnPtr = NULL;
				m_State = State_Dead;
			}
		}

	}
}
