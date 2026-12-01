/*	-------------------------------------------------------------------------------------------------------
	(c) 1991-2012 Take-Two Interactive Software and its subsidiaries.  Developed by Firaxis Games.
	Sid Meier's Civilization V, Civ, Civilization, 2K Games, Firaxis Games, Take-Two Interactive Software
	and their respective logos are all trademarks of Take-Two interactive Software, Inc.
	All other marks and trademarks are the property of their respective owners.
	All rights reserved.
	------------------------------------------------------------------------------------------------------- */
//+++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++
//!	 \file		CvLuaSupport.cpp
//!  \brief     Private implementation of the Gamecore Lua framework.
//!
//!		This file includes methods for registering game data w/ Lua.
//!
//+++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++
#include <CvGameCoreDLLPCH.h>
#include "CvLuaSupport.h"
#include "CvLuaEnums.h"
#include "CvLuaFractal.h"
#include "CvLuaGameInfo.h"
#include "CvLuaMap.h"
#include "CvLuaGame.h"
#include "CvLuaPlayer.h"
#include "CvLuaTeam.h"

//------------------------------------------------------------------------------
// Utility methods
//------------------------------------------------------------------------------
bool luaL_optbool(lua_State *L, int idx, bool bdefault)
{
	if (lua_isnoneornil(L, idx))
	{
		return bdefault;
	}
	else
	{
		return (bool)lua_toboolean(L, idx);
	}
}

//------------------------------------------------------------------------------
void LuaSupport::RegisterScriptData(lua_State *L)
{
	CvLuaEnums::Register(L);
	CvLuaFractal::Register(L);
	CvLuaGameInfo::Register(L);
	CvLuaMap::Register(L);
	CvLuaGame::Register(L);
	CvLuaPlayer::Register(L);
	CvLuaTeam::Register(L);
}

//------------------------------------------------------------------------------
void LuaSupport::DumpCallStack(lua_State *L)
{
	for (int i = 1; i < 10; ++i)
	{
		lua_Debug ar;
		if (lua_getstack(L, i, &ar))
		{
			lua_getinfo(L, "Sl", &ar);
			if (ar.currentline > 0)
			{
				FStringFixedBuffer(szTemp, 512);
				szTemp.Format("%s:%d\n", (ar.source) ? ar.source : "", ar.currentline);
				OutputDebugString(szTemp.c_str());
			}
		}
	}
}

//------------------------------------------------------------------------------
// Helpers for the script call wrappers below
//------------------------------------------------------------------------------
namespace
{
	// Releases the game core lock for the lifetime of the object (if we hold it) and ALWAYS takes it back,
	// even on an early return, so a failed call can never leave the game core unlocked/deadlocked
	class CvScopedGameCoreUnlock
	{
	public:
		CvScopedGameCoreUnlock() : m_bHadLock(gDLL->HasGameCoreLock())
		{
			if (m_bHadLock)
				gDLL->ReleaseGameCoreLock();
		}
		~CvScopedGameCoreUnlock()
		{
			if (m_bHadLock)
				gDLL->GetGameCoreLock();
		}

	private:
		CvScopedGameCoreUnlock(const CvScopedGameCoreUnlock &);
		CvScopedGameCoreUnlock &operator=(const CvScopedGameCoreUnlock &);
		bool m_bHadLock;
	};

	// Guards against a Lua handler re-triggering the same hook until the stack overflows
	static int s_iScriptCallDepth = 0;
	const int MAX_SCRIPT_CALL_DEPTH = 32;

	class CvScriptCallDepth
	{
	public:
		CvScriptCallDepth() { ++s_iScriptCallDepth; }
		~CvScriptCallDepth() { --s_iScriptCallDepth; }
		bool IsTooDeep() const { return s_iScriptCallDepth > MAX_SCRIPT_CALL_DEPTH; }

	private:
		CvScriptCallDepth(const CvScriptCallDepth &);
		CvScriptCallDepth &operator=(const CvScriptCallDepth &);
	};
}

//------------------------------------------------------------------------------
bool LuaSupport::CallHook(ICvEngineScriptSystem1 *pkScriptSystem, const char *szName, ICvEngineScriptSystemArgs1 *args, bool &value)
{
	if (!pkScriptSystem)
		return false;

	CvScriptCallDepth depth;
	if (depth.IsTooDeep())
	{
		CUSTOMLOG("Script call depth exceeded for event %s", szName);
		return false;
	}

	// Must release our lock so that if the main thread has the Lua lock and is waiting for the Game Core lock, we don't freeze
	CvScopedGameCoreUnlock unlock;
	return pkScriptSystem->CallHook(szName, args, value);
}

//------------------------------------------------------------------------------
bool LuaSupport::CallTestAll(ICvEngineScriptSystem1 *pkScriptSystem, const char *szName, ICvEngineScriptSystemArgs1 *args, bool &value)
{
	if (!pkScriptSystem)
		return false;

	CvScriptCallDepth depth;
	if (depth.IsTooDeep())
	{
		CUSTOMLOG("Script call depth exceeded for event %s", szName);
		return false;
	}

	// Must release our lock so that if the main thread has the Lua lock and is waiting for the Game Core lock, we don't freeze
	CvScopedGameCoreUnlock unlock;
	return pkScriptSystem->CallTestAll(szName, args, value);
}

//------------------------------------------------------------------------------
bool LuaSupport::CallTestAny(ICvEngineScriptSystem1 *pkScriptSystem, const char *szName, ICvEngineScriptSystemArgs1 *args, bool &value)
{
	if (!pkScriptSystem)
		return false;

	CvScriptCallDepth depth;
	if (depth.IsTooDeep())
	{
		CUSTOMLOG("Script call depth exceeded for event %s", szName);
		return false;
	}

	// Must release our lock so that if the main thread has the Lua lock and is waiting for the Game Core lock, we don't freeze
	CvScopedGameCoreUnlock unlock;
	return pkScriptSystem->CallTestAny(szName, args, value);
}

//------------------------------------------------------------------------------
bool LuaSupport::CallAccumulator(_In_ ICvEngineScriptSystem1 *pkScriptSystem, _In_z_ const char *szName, _In_opt_ ICvEngineScriptSystemArgs1 *args, int &value)
{
	if (!pkScriptSystem)
		return false;

	CvScriptCallDepth depth;
	if (depth.IsTooDeep())
	{
		CUSTOMLOG("Script call depth exceeded for event %s", szName);
		return false;
	}

	// Must release our lock so that if the main thread has the Lua lock and is waiting for the Game Core lock, we don't freeze
	CvScopedGameCoreUnlock unlock;
	return pkScriptSystem->CallAccumulator(szName, args, value);
}

//------------------------------------------------------------------------------
bool LuaSupport::CallAccumulator(_In_ ICvEngineScriptSystem1 *pkScriptSystem, _In_z_ const char *szName, _In_opt_ ICvEngineScriptSystemArgs1 *args, float &value)
{
	if (!pkScriptSystem)
		return false;

	CvScriptCallDepth depth;
	if (depth.IsTooDeep())
	{
		CUSTOMLOG("Script call depth exceeded for event %s", szName);
		return false;
	}

	// Must release our lock so that if the main thread has the Lua lock and is waiting for the Game Core lock, we don't freeze
	CvScopedGameCoreUnlock unlock;
	return pkScriptSystem->CallAccumulator(szName, args, value);
}

//------------------------------------------------------------------------------