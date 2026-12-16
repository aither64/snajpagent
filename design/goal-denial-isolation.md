<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Isolate a denied automatic goal turn

Status: implemented for attributed automatic goal turns.

A session can keep independent goals active for weeks without operator input.
Previously, an automatic turn projected all active goals without identifying
an owner. A terminal refusal paused the entire set. Merely restarting that
scheduler would have kept the denied work in the next request.

## Behavior

- Assign one active goal to each new automatic goal turn. Record that ID on
  the turn boundary and retain it across checkpoint, resume and fork. Select
  fairly among ready goals; operator input and armed queues keep precedence.
  A historical or ordinary input turn without a bound owner retains the
  conservative stop. The goal list is status, not permission to act on a
  different goal in a bound turn.
- Preserve terminal provider denials and model refusals. Close the owning turn
  and hold its goal with a durable reason. A process loss between the denial
  and the turn boundary must result in the same hold before dispatch, without
  replaying an uncertain tool result or automatically switching routes.
- An automatic turn for a different, independent goal may use ordinary
  workspace permissions. It must not receive the denied request as work to
  perform. A separate continuation needs a scoped context and no access to the
  denied turn through automatic history projection or history tools. Never
  treat a different goal name alone as proof that the action is independent.
- Leave the denied goal held. The model cannot clear a provider hold as part
  of sibling work, and a timer cannot retry it. Present the concrete blocker in
  existing goal status. A task whose approval or effect depends on a held
  action needs its own dependency blocker. Request scoping is not a workspace
  sandbox; approved sibling work retains the ordinary process permissions.

## Acceptance

Use a local synthetic provider. Run a harmless first goal with an intentionally
refused step and independent goals with measurable local artifacts. Show that
the unpatched owner stops siblings. Show that the new owner retains the refusal
and completes the independent artifacts, including after process loss and
resume without a new operator prompt. Assert that provider traffic does not
replay the denied request and no denied tool executes. Keep single-goal stops,
operator cancellation, deferred steering and queue precedence covered. Include
a journal fixture from before goal attribution, which must not assume an owner.
