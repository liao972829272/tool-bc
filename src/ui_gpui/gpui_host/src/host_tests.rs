use super::*;

fn bare_toggle_cmd() -> HostUiCommand {
    HostUiCommand::ShowSearch {
        initial_query: None,
        folder_scope: None,
        is_toggle: true,
    }
}

#[test]
fn search_visibility_gate_prevents_stale_async_reveal_after_rapid_double_toggle() {
    let mut gate = SearchVisibilityGate::default();
    assert!(!gate.desired_visible);
    assert_eq!(gate.toggle_epoch, 0);

    // 1. 隐藏态首次按 Alt+Space -> 期望显现，获取 epoch = 1
    let d1 = gate.decide_for_existing(true, false, false, false, false);
    assert_eq!(d1, SearchToggleDecision::Show { epoch: 1 });
    assert!(gate.is_show_epoch_current(1));

    // 2. 异步复显尚未落地 (visible_now = false) 时极速连按第二次 Alt+Space -> 权威逻辑态直接翻转隐藏
    let d2 = gate.decide_for_existing(true, false, false, false, false);
    assert_eq!(d2, SearchToggleDecision::Hide { epoch: 2 });
    assert!(!gate.desired_visible);
    // 第 1 次在途异步复显闭包校验 epoch = 1 立即失效作废
    assert!(!gate.is_show_epoch_current(1));

    // 3. 再次按 Alt+Space -> 正常重新显现 (epoch = 3)
    let d3 = gate.decide_for_existing(true, false, false, false, false);
    assert_eq!(d3, SearchToggleDecision::Show { epoch: 3 });
    assert!(gate.is_show_epoch_current(3));

    // 4. 失焦/ESC/叉号触发隐藏同步 -> desired_visible 复位且 epoch 递增，旧任务立刻作废
    let e4 = gate.mark_hidden();
    assert_eq!(e4, 4);
    assert!(!gate.desired_visible);
    assert!(!gate.is_show_epoch_current(3));
}

#[test]
fn search_visibility_gate_handles_opening_toggles_and_background_refocus() {
    let mut gate = SearchVisibilityGate::default();
    // 冷启建窗中连续翻转：开 -> 关 -> 开
    let open_epoch = gate.begin_show();
    assert_eq!(open_epoch, 1);
    assert_eq!(
        gate.decide_while_opening(true, false),
        SearchToggleDecision::Hide { epoch: 2 }
    );
    assert!(!gate.is_show_epoch_current(open_epoch));
    assert_eq!(
        gate.decide_while_opening(true, false),
        SearchToggleDecision::Show { epoch: 3 }
    );
    assert!(gate.is_show_epoch_current(3));

    // 窗口固定可见但被其他软件遮挡在后台 (visible=true, fg=false, recently_shown=false)：
    // 按 Alt+Space 必须裁决为 Show 重新拉回前台而非误隐藏
    assert_eq!(
        gate.decide_for_existing(true, false, false, true, false),
        SearchToggleDecision::Show { epoch: 4 }
    );

    // 窗口在前台获焦时按 Alt+Space -> 裁决为 Hide
    assert_eq!(
        gate.decide_for_existing(true, false, true, true, false),
        SearchToggleDecision::Hide { epoch: 5 }
    );

    // 带显式查询参数时始终 Show，绝不误隐藏
    let _ = gate.begin_show();
    assert!(matches!(
        gate.decide_for_existing(true, true, true, true, true),
        SearchToggleDecision::Show { .. }
    ));
}

#[test]
fn coalesce_search_toggle_batch_cancels_even_pairs_and_preserves_odd_and_payloads() {
    // 隐藏态同帧连续 2 条无参 toggle -> 完全抵消为空
    let pair = coalesce_search_toggle_batch(vec![bare_toggle_cmd(), bare_toggle_cmd()], false);
    assert!(pair.is_empty());

    // 隐藏态同帧连续 3 条无参 toggle -> 折叠为 1 条
    let triple = coalesce_search_toggle_batch(
        vec![bare_toggle_cmd(), bare_toggle_cmd(), bare_toggle_cmd()],
        false,
    );
    assert_eq!(triple.len(), 1);

    // 带 query 的 ShowSearch 绝不被抵消
    let with_query = coalesce_search_toggle_batch(
        vec![
            HostUiCommand::ShowSearch {
                initial_query: Some("cargo".into()),
                folder_scope: None,
                is_toggle: true,
            },
            bare_toggle_cmd(),
        ],
        false,
    );
    assert_eq!(with_query.len(), 2);

    // 前台可见态不提前抵消（交给状态机结合 QuickLook 预览语义裁决）
    let fg_pair =
        coalesce_search_toggle_batch(vec![bare_toggle_cmd(), bare_toggle_cmd()], true);
    assert_eq!(fg_pair.len(), 2);
}
