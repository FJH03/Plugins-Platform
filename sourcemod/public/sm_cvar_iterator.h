#ifndef _INCLUDE_SOURCEMOD_CVAR_ITERATOR_H_
#define _INCLUDE_SOURCEMOD_CVAR_ITERATOR_H_

#include <icvar.h>

#if SOURCE_ENGINE == SE_CSGO && defined(_WIN64)
#include <tier0/memalloc.h>

class ScopedCvarIterator
{
	// Expose the existing virtual factory without changing ICvar's ABI.
	struct FactoryAccess : ICvar
	{
		using ICvar::FactoryInternalIterator;
		using ICvar::ICVarIteratorInternal;
	};

public:
	explicit ScopedCvarIterator(ICvar *cvars)
	  : iter_((cvars->*&FactoryAccess::FactoryInternalIterator)())
	{
	}

	~ScopedCvarIterator()
	{
		// Win64 CS:GO's concrete iterator has a trivial destructor and is
		// allocated by vstdlib through the engine's allocator.
		g_pMemAlloc->Free(iter_);
	}

	ScopedCvarIterator(const ScopedCvarIterator &) = delete;
	ScopedCvarIterator &operator=(const ScopedCvarIterator &) = delete;

	void SetFirst() { iter_->SetFirst(); }
	bool IsValid() { return iter_->IsValid(); }
	void Next() { iter_->Next(); }
	ConCommandBase *Get() { return iter_->Get(); }

private:
	FactoryAccess::ICVarIteratorInternal *iter_;
};
#else
using ScopedCvarIterator = ICvar::Iterator;
#endif

#endif
