#pragma once
#if WITH_EDITOR

#include <memory>

class IEditorPropertyDrawer;

// The Inspector's Job section (docs/gameplay_activities_plan.md J3): a job's kind and the keys of game::JobKeys its kind
// takes, each through editorjob::SetKey -- the road setJob takes -- one undo entry an edit (a drag is one), and what Play
// will find wrong with it.
std::unique_ptr<IEditorPropertyDrawer> MakeJobPropertyDrawer();

#endif // WITH_EDITOR
