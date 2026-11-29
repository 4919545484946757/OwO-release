#include "owo/compatibility/input_context.h"
#include "owo/compatibility/accessible_edit.h"
#include "owo/compatibility/uia_text_verifier.h"
#include <iostream>
#include <future>
#include <thread>

namespace {
std::atomic<unsigned> provider_calls{};
std::atomic<unsigned> provider_completed{};
std::atomic<bool> ran_on_caller{};
DWORD caller_thread{};
HANDLE unblock_provider{};

owo::compatibility::UiaTextVerifier::Proof slow_provider(owo::compatibility::UiaTextVerifier::Proof target) {
    if (GetCurrentThreadId() == caller_thread) ran_on_caller=true;
    ++provider_calls;
    WaitForSingleObject(unblock_provider, 2500);
    ++provider_completed;
    target.ready = true;
    target.access = {owo::compatibility::Decision::allowed, owo::compatibility::Reason::verified};
    if (target.geometry_requested) target.anchor = RECT{24, 36, 24, 56};
    return target;
}
}

int main() {
    using namespace owo::compatibility;
    int failures{};
    auto check = [&](bool value, const char* label) { if (!value) { ++failures; std::cerr << label << '\n'; } };
    check(evaluate_edit({}).decision == Decision::unknown, "missing evidence is unknown");
    const auto handle=reinterpret_cast<HWND>(static_cast<UINT_PTR>(1));
    UiaTextVerifier::Proof sample{handle,10,20,1000,1,{Decision::allowed,Reason::verified},S_OK};
    check(UiaTextVerifier::current(sample,handle,10,20,1,1050),"current UIA proof identity");
    check(!UiaTextVerifier::current(sample,handle,10,20,1,1151),"expired UIA proof rejected");
    check(!UiaTextVerifier::current(sample,handle,10,20,2,1050),"old UIA revision rejected");
    check(!UiaTextVerifier::current(sample,handle,11,20,1,1050),"wrong UIA process rejected");
    check(!UiaTextVerifier::current(sample,handle,10,21,1,1050),"wrong UIA thread rejected");
    check(!UiaTextVerifier::current(sample,nullptr,10,20,1,1050),"wrong UIA focus rejected");
    check(!UiaTextVerifier::current(sample,handle,10,20,1,999),"invalid UIA clock rejected");
    const RECT editor{-1300, 115, -990, 148}, caret{-1284, 121, -1284, 141};
    const auto positioned = candidate_edit_geometry(editor, caret);
    const auto zero_height = candidate_edit_geometry(editor, RECT{-1284, 131, -1284, 131});
    const auto outside = candidate_edit_geometry(editor, RECT{-1400, 121, -1400, 141});
    const auto wide = candidate_edit_geometry(editor, editor);
    const RECT below_editor{-1300, 115, -1300, 148};
    check(positioned && EqualRect(&*positioned, &caret),"active zero-width caret inside edit on a secondary monitor");
    check(zero_height && outside && wide && EqualRect(&*zero_height, &below_editor) &&
          EqualRect(&*outside, &below_editor) && EqualRect(&*wide, &below_editor),
          "empty, off-editor or whole-editor caret falls back to edit bounds");
    check(!candidate_edit_geometry({0, 0, 0, 0}),"missing editor bounds never create an anchor");
    AccessibleEditEvidence denied;
    denied.result = S_OK;
    denied.resolution = {Decision::denied, Reason::password};
    const UiaCaretProof allowed_uia{{Decision::allowed,Reason::verified},S_OK,caret};
    const auto protected_proof = UiaTextVerifier::policy(sample,denied,allowed_uia);
    check(protected_proof.ready && protected_proof.access.reason == Reason::password &&
          !protected_proof.allow_scope_fallback && !protected_proof.typing_only &&
          !protected_proof.anchor,
          "explicit password evidence cannot be downgraded by another provider");
    denied.role=ROLE_SYSTEM_CLIENT;
    denied.state=STATE_SYSTEM_FOCUSED|STATE_SYSTEM_INVISIBLE;
    denied.resolution={Decision::denied,Reason::disabled};
    const auto wrapper = UiaTextVerifier::policy(sample,denied,allowed_uia);
    check(wrapper.typing_only && !wrapper.allow_scope_fallback && wrapper.anchor &&
        EqualRect(&*wrapper.anchor, &caret),"verified wrapper permits ordinary typing and focus-bound geometry only");
    check(!UiaTextVerifier::policy(sample,denied,{}).allow_scope_fallback,"unverified wrapper remains blocked");
    denied.resolution.reason=Reason::focus_mismatch;
    check(UiaTextVerifier::policy(sample,denied,allowed_uia).access.reason==Reason::focus_mismatch,
          "UIA cannot override mismatched focus even if earlier MSAA facts described a wrapper");
    VARIANT password{}, enabled{}, read_only{};
    password.vt=enabled.vt=read_only.vt=VT_BOOL;
    enabled.boolVal=VARIANT_TRUE;
    const auto focused_edit = [&](bool same=true, bool focused=true, CONTROLTYPEID type=UIA_EditControlTypeId) {
        return evaluate_uia_focused_edit(same,focused,type,password,enabled,read_only);
    };
    check(focused_edit().decision==Decision::allowed,"focused custom edit with explicit writable metadata");
    check(focused_edit(false).decision!=Decision::allowed,"unrelated process cannot authorize");
    check(focused_edit(true,false).decision!=Decision::allowed,"stale focus cannot authorize");
    check(focused_edit(true,true,UIA_PaneControlTypeId).decision!=Decision::allowed,"generic wrapper cannot use edit metadata fallback");
    read_only.vt=VT_UNKNOWN;
    check(focused_edit().decision==Decision::unknown,"unsupported or mixed readonly property cannot authorize");
    password.boolVal=VARIANT_TRUE;
    check(focused_edit().reason==Reason::password,"password denied even with missing readonly metadata");
    password.boolVal=VARIANT_FALSE; enabled.boolVal=VARIANT_FALSE; read_only.vt=VT_BOOL;
    check(focused_edit().reason==Reason::disabled,"disabled edit denied");
    enabled.boolVal=VARIANT_TRUE; read_only.boolVal=VARIANT_TRUE;
    check(focused_edit().reason==Reason::read_only,"readonly edit denied");
    read_only.boolVal=VARIANT_FALSE; password.vt=VT_EMPTY;
    check(focused_edit().decision==Decision::unknown,"unsupported password property cannot authorize");
    VARIANT role{}, state{}; role.vt=state.vt=VT_I4;
    role.lVal=ROLE_SYSTEM_TEXT; state.lVal=STATE_SYSTEM_FOCUSED|STATE_SYSTEM_FOCUSABLE;
    check(evaluate_accessible_edit(S_OK,role,S_OK,state).decision==Decision::allowed,"focused MSAA writable text supplies independent metadata");
    for(auto restriction:{STATE_SYSTEM_PROTECTED,STATE_SYSTEM_READONLY,STATE_SYSTEM_UNAVAILABLE,STATE_SYSTEM_INVISIBLE}){
        state.lVal=STATE_SYSTEM_FOCUSED|restriction;
        check(evaluate_accessible_edit(S_OK,role,S_OK,state).decision!=Decision::allowed,"MSAA unsafe state rejected");
    }
    state.lVal=STATE_SYSTEM_FOCUSED;
    check(evaluate_accessible_edit(E_FAIL,role,S_OK,state).decision==Decision::unknown,"MSAA role failure is not evidence");
    check(evaluate_accessible_edit(S_OK,role,E_FAIL,state).decision==Decision::unknown,"MSAA state failure is not evidence");
    role.lVal=ROLE_SYSTEM_GROUPING;
    check(evaluate_accessible_edit(S_OK,role,S_OK,state).decision!=Decision::allowed,"generic MSAA grouping never authorizes");
    state.lVal=STATE_SYSTEM_FOCUSED|STATE_SYSTEM_PROTECTED;
    check(evaluate_accessible_edit(S_OK,role,S_OK,state).reason==Reason::password,"explicit MSAA password overrides unknown role and all fallback providers");
    state.lVal=STATE_SYSTEM_FOCUSED|STATE_SYSTEM_READONLY;
    check(evaluate_accessible_edit(S_OK,role,S_OK,state).reason==Reason::read_only,"explicit MSAA readonly overrides unknown role");
    role.lVal=ROLE_SYSTEM_CLIENT; state.lVal=STATE_SYSTEM_FOCUSED|STATE_SYSTEM_INVISIBLE|STATE_SYSTEM_FOCUSABLE;
    check(is_unresolved_client_wrapper(role.lVal,state.lVal) &&
        evaluate_accessible_edit(S_OK,role,S_OK,state).decision==Decision::denied,
        "invisible wrapper stays denied unless the TSF caller independently verifies the real editor for typing");
    for(auto restriction:{STATE_SYSTEM_PROTECTED,STATE_SYSTEM_READONLY,STATE_SYSTEM_UNAVAILABLE}){
        state.lVal=STATE_SYSTEM_FOCUSED|STATE_SYSTEM_INVISIBLE|restriction;
        check(!is_unresolved_client_wrapper(role.lVal,state.lVal) &&
            evaluate_accessible_edit(S_OK,role,S_OK,state).decision==Decision::denied,
            "client wrapper must retain all explicit safety denials");
    }
    role.lVal=ROLE_SYSTEM_TEXT; state.lVal=0;
    check(evaluate_accessible_edit(S_OK,role,S_OK,state).decision!=Decision::allowed,"unfocused MSAA text rejected");
    state.vt=VT_EMPTY;
    check(evaluate_accessible_edit(S_OK,role,S_OK,state).decision==Decision::unknown,"absent MSAA state is unknown");
    EditEvidence e{true, true, true, true, true, false, false};
    check(evaluate_edit(e).decision == Decision::allowed, "verified writable focused edit");
    e.password = true;
    check(evaluate_edit(e).reason == Reason::password, "password denied");
    e.password = false; e.read_only = true;
    check(evaluate_edit(e).decision == Decision::denied, "readonly denied");
    e.read_only = false; e.enabled = false;
    check(evaluate_edit(e).reason == Reason::disabled, "disabled denied");
    e.enabled = true; e.focus_matches = false;
    check(evaluate_edit(e).reason == Reason::focus_mismatch, "stale focus denied");
    e.focus_matches = true; e.properties_known = false;
    check(evaluate_edit(e).decision == Decision::unknown, "unknown readonly or password never authorizes");
    auto parent = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 100, 100, nullptr, nullptr, nullptr, nullptr);
    auto edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD, 0, 0, 20, 20, parent, nullptr, nullptr, nullptr);
    check(parent && edit, "real native fixtures");
    WNDCLASSW superclass{};
    check(GetClassInfoW(nullptr,L"EDIT",&superclass)!=FALSE,"system edit class metadata");
    superclass.hInstance=GetModuleHandleW(nullptr);superclass.lpszClassName=L"OwOCompatibilityEditSubclass";
    check(RegisterClassW(&superclass)!=0,"register real edit superclass fixture");
    auto subclass=CreateWindowW(superclass.lpszClassName,L"",WS_CHILD,0,0,20,20,parent,nullptr,superclass.hInstance,nullptr);
    check(inspect_native_edit(parent,subclass,GetCurrentProcessId(),GetCurrentThreadId()).decision==Decision::allowed,
          "native edit superclass identity is not its framework class name");
    check(inspect_native_edit(parent, edit, GetCurrentProcessId(), GetCurrentThreadId()).decision == Decision::allowed,
          "verified native evidence");
    EnableWindow(parent, FALSE);
    check(inspect_native_edit(parent, edit, GetCurrentProcessId(), GetCurrentThreadId()).decision == Decision::denied,
          "disabled ancestor cannot authorize child");
    EnableWindow(parent, TRUE);
    check(inspect_native_edit(parent, edit, 0, GetCurrentThreadId()).decision != Decision::allowed, "wrong PID rejected");
    check(inspect_native_edit(parent, edit, GetCurrentProcessId(), 0).decision != Decision::allowed, "wrong thread rejected");
    check(inspect_native_edit(edit, parent, GetCurrentProcessId(), GetCurrentThreadId()).decision != Decision::allowed,
          "unrelated view rejected");
    std::promise<HWND> ready;
    std::thread owner([&]{
        auto view=CreateWindowW(L"STATIC",L"",WS_OVERLAPPED,0,0,100,100,nullptr,nullptr,nullptr,nullptr);
        ready.set_value(view);MSG message{};
        while(GetMessageW(&message,nullptr,0,0)>0){TranslateMessage(&message);DispatchMessageW(&message);}
        DestroyWindow(view);
    });
    const auto cross_view=ready.get_future().get();
    auto cross_edit=CreateWindowW(L"EDIT",L"",WS_CHILD,0,0,20,20,cross_view,nullptr,nullptr,nullptr);
    check(inspect_native_edit(cross_view,cross_edit,GetCurrentProcessId(),GetCurrentThreadId()).decision==Decision::allowed,
          "same-process cross-thread view retains independently verified focused edit identity");
    if(cross_edit)DestroyWindow(cross_edit);
    PostThreadMessageW(GetWindowThreadProcessId(cross_view,nullptr),WM_QUIT,0,0);owner.join();
    if (parent) DestroyWindow(parent);
    unblock_provider = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!unblock_provider) return 2;
    caller_thread=GetCurrentThreadId();
    const auto wait_calls = [](unsigned n) {
        const auto deadline=GetTickCount64()+700;
        while (provider_calls.load()<n && GetTickCount64()<deadline) Sleep(5);
        return provider_calls.load()>=n;
    };
    auto old = std::make_unique<UiaTextVerifier>(slow_provider);
    check(!old->snapshot(handle,10,20).ready && wait_calls(1),"focus request returns while provider waits");
    const auto before_retire=GetTickCount64();
    old->invalidate();
    old.reset();
    check(GetTickCount64()-before_retire<400 && provider_completed.load()==0,
          "focus change and deactivation neither wait for nor cancel the app's provider");
    auto next = std::make_unique<UiaTextVerifier>(slow_provider);
    (void)next->snapshot(handle,10,20);
    check(wait_calls(2),"a new focus can verify while the retired provider is blocked");
    next->invalidate();
    const auto replacement_handle = reinterpret_cast<HWND>(static_cast<UINT_PTR>(2));
    check(!next->snapshot(replacement_handle,10,20).ready,"switching focus does not reuse the old result");
    UiaTextVerifier saturated(slow_provider);
    for (unsigned i=0;i<10;++i)
        check(!saturated.snapshot(handle,10,20).ready,"worker budget exhaustion fails closed");
    check(provider_calls.load()==2,"rapid switches cannot create unbounded metadata workers");
    check(!ran_on_caller.load(),"provider calls never run on the caller's UI thread");
    SetEvent(unblock_provider);
    check(wait_calls(3),"latest focus resumes after the blocked probe completes");
    const auto new_deadline=GetTickCount64()+450;
    bool current_replacement=false;
    while (GetTickCount64()<new_deadline) {
        const auto result=next->snapshot(replacement_handle,10,20);
        if (result.ready) { current_replacement=result.focus==replacement_handle;break; }
        Sleep(5);
    }
    check(current_replacement,"late metadata for retired focus cannot overwrite the fresh result");
    bool geometry_ready=false;
    const auto geometry_deadline=GetTickCount64()+550;
    while(GetTickCount64()<geometry_deadline){
        const auto result=next->snapshot(replacement_handle,10,20,true);
        if(result.anchor){geometry_ready=true;break;}
        Sleep(5);
    }
    check(geometry_ready,"geometry demand refreshes metadata off the caller thread");
    next->invalidate_candidate_geometry();
    const auto geometry_discarded=next->snapshot(replacement_handle,10,20);
    check(geometry_discarded.ready && geometry_discarded.access.decision==Decision::allowed &&
          !geometry_discarded.anchor,"retired composition discards geometry, not ordinary typing metadata");
    next.reset();
    {
        static std::atomic_bool first_denial;
        UiaTextVerifier verifier([](UiaTextVerifier::Proof target) {
            target.ready = true;
            if (!first_denial.exchange(true)) target.access = {Decision::denied, Reason::password};
            return target;
        });
        bool denied{};
        const auto deadline = GetTickCount64() + 1000;
        do {
            denied = verifier.snapshot(replacement_handle, 10, 20).game_restricted;
            if (!denied) Sleep(5);
        } while (!denied && GetTickCount64() < deadline);
        check(denied, "known password veto received for explicit game typing");
        Sleep(180);
        const auto pending = verifier.snapshot(replacement_handle, 10, 20);
        check(!pending.ready && pending.game_restricted, "expired denial stays a veto, not fresh edit proof");
        Sleep(30);
        check(verifier.snapshot(replacement_handle, 10, 20).game_restricted,
              "inconclusive recheck cannot clear a known game typing veto");
        verifier.invalidate();
        check(!verifier.snapshot(replacement_handle, 10, 20).game_restricted,
              "new focus revision does not inherit the old game veto");
    }
    {
        static std::atomic<unsigned> prefetched_unknown{};
        UiaTextVerifier prefetch_only([](UiaTextVerifier::Proof target) {
            target.ready = true;
            target.allow_scope_fallback = true;
            ++prefetched_unknown;
            return target;
        });
        const auto deadline = GetTickCount64() + 450;
        do {
            prefetch_only.prefetch(replacement_handle, 10, 20);
            Sleep(5);
        } while (!prefetched_unknown && GetTickCount64() < deadline);
        check(prefetched_unknown == 1, "new focus starts an asynchronous metadata probe before any keyboard use");
        Sleep(180);
        check(prefetched_unknown == 1, "focus on an unproven control does not start continuous polling");
    }
    // All fake waiters have observed the signalled event; leave the process
    // handle valid until exit for any worker concurrently retiring.
    return failures ? 1 : 0;
}
