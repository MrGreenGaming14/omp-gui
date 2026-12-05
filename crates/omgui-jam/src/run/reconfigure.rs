use super::{Action, Loaded, NodeKind, NodeState, Progress, Run, RunStatus, Trigger};
use crate::graph::Edge;
use std::collections::{HashMap, VecDeque};

impl Run {
    /// Apply a checked graph without restarting retained visits.
    pub fn reconfigure(&mut self, loaded: Loaded) -> Result<Vec<Action>, String> {
        self.reconfigure_by(loaded, crate::USER)
    }

    pub fn reconfigure_by(&mut self, loaded: Loaded, by: &str) -> Result<Vec<Action>, String> {
        if self.status == RunStatus::Cancelled { return Err("A cancelled jam run cannot be changed.".into()) }
        let previous = std::mem::replace(&mut self.loaded, loaded);
        self.log(None, format!("Graph edited by {by}"));
        if self.scopes.is_empty() {
            self.initial_author = Some(by.into());
            if self.status != RunStatus::Paused { self.status = RunStatus::Running; }
            return Ok(self.start());
        }
        self.scopes[0].args.clone_from(&self.loaded.args);

        let mut by_scope = vec![Vec::new(); self.scopes.len()];
        for (id, group) in self.groups.iter().enumerate() {
            if !self.scopes[group.scope].closed { by_scope[group.scope].push(id); }
        }
        // Parent groups are remapped first; an active instance can then find its new graph.
        for (scope, groups) in by_scope.into_iter().enumerate() {
            if self.scopes[scope].closed { continue }
            let name = if let Some((row, parent)) = self.scopes[scope].parent {
                let group = &self.groups[parent];
                let Some(node) = group.node.filter(|_| !self.scopes[group.scope].closed) else {
                    self.scopes[scope].closed = true;
                    self.scopes[scope].triggers.clear();
                    self.finish_node(row, NodeState::Cancelled);
                    continue;
                };
                match &self.graph(group.scope).nodes[node].kind {
                    NodeKind::Graph { graph, .. } => graph.clone(),
                    // If an instance changes kind, let its in-flight child finish.
                    NodeKind::Agent(_) | NodeKind::Program(_) => {
                        let name = self.scopes[scope].graph.clone();
                        keep_graph(&mut self.loaded, &previous, &name);
                        name
                    }
                }
            } else {
                self.loaded.root.clone()
            };
            self.remap_scope(scope, name, &previous, groups, by);
        }
        self.queue.retain(|job| {
            let group = &self.groups[job.group];
            group.node.is_some() && !self.scopes[group.scope].closed
        });
        let mut actions = Vec::new();
        let removed: Vec<_> = self.live_rows().filter_map(|(row, group)| {
            let group = &self.groups[group];
            (group.node.is_none() || self.scopes[group.scope].closed).then_some(row)
        }).collect();
        for row in removed { self.stop(row, &mut actions); }
        for scope in 0..self.scopes.len() { self.activate_new(scope); }

        if !self.active() {
            if self.queue.is_empty() && self.settled.is_empty() { return Ok(actions) }
            self.status = RunStatus::Running;
            self.ended = None;
            self.failure = None;
        }
        actions.extend(self.pump());
        Ok(actions)
    }

    fn remap_scope(&mut self, scope: usize, name: String, previous: &Loaded, groups: Vec<usize>, by: &str) {
        let old = previous.graph(&self.scopes[scope].graph);
        let new = self.loaded.graph(&name);
        let ids: HashMap<_, _> = new.nodes.iter().enumerate().map(|(i, node)| (node.id.as_str(), i)).collect();
        let map: Vec<_> = old.nodes.iter().map(|node| ids.get(node.id.as_str()).copied()).collect();
        let state = &mut self.scopes[scope];
        let mut progress: Vec<_> = new.nodes.iter().map(|_| Progress {
            added_by: Some(by.into()), added_at: Some(self.clock), ..Progress::default()
        }).collect();
        for (index, was) in std::mem::take(&mut state.progress).into_iter().enumerate() {
            if let Some(node) = map[index] { progress[node] = was; }
        }
        state.progress = progress;
        state.graph = name;

        for id in groups {
            let group = &self.groups[id];
            if let Some(index) = group.node {
                let mapped = map[index];
                let outcomes = &old.nodes[index].outcomes;
                let snapshot = if group.remaining == 0 && group.outcome.is_none() {
                    self.group_outcome(group, outcomes)
                } else { None };
                let group = &mut self.groups[id];
                group.node = mapped;
                if snapshot.is_some() { group.outcome = snapshot; }
                if let Some(node) = mapped && group.remaining > 0 && !group.rows.is_empty()
                    && group.outcomes.is_none() && *outcomes != new.nodes[node].outcomes
                {
                    group.outcomes = Some(outcomes.clone());
                }
            } else if let Some(&row) = group.rows.first() && let Some(&node) = ids.get(self.nodes[row].node.as_str()) {
                // Re-adding a removed id must not reuse its historical session path.
                let progress = &mut self.scopes[scope].progress[node];
                progress.visit = progress.visit.max(group.visit);
            }
        }

        let mut old_edges: HashMap<_, VecDeque<_>> = HashMap::new();
        for (i, edge) in old.edges.iter().enumerate() { old_edges.entry(edge_key(edge)).or_default().push_back(i); }
        let mut edge_map = vec![None; old.edges.len()];
        let old_visits = std::mem::take(&mut self.scopes[scope].edge_visits);
        let mut visits = vec![0; new.edges.len()];
        let mut seed = Vec::new();
        for (index, edge) in new.edges.iter().enumerate() {
            if let Some(old) = old_edges.get_mut(&edge_key(edge)).and_then(VecDeque::pop_front) {
                edge_map[old] = Some(index);
                visits[index] = old_visits[old];
            } else {
                let (Some(&from), Some(&to)) = (ids.get(edge.from.as_str()), ids.get(edge.to.as_str())) else { continue };
                let state = &self.scopes[scope];
                if state.progress[to].latest.is_none() && state.progress[from].unfinished == 0
                    && state.progress[from].latest.is_some_and(|id| self.groups[id].outcome.as_deref() == Some(&edge.on))
                {
                    seed.push(index);
                }
            }
        }
        let state = &mut self.scopes[scope];
        state.edge_visits = visits;
        state.triggers = std::mem::take(&mut state.triggers).into_iter().filter_map(|trigger| match trigger {
            Trigger::Edge { edge } => edge_map[edge].map(|edge| Trigger::Edge { edge }),
            Trigger::LegacyTarget(node) => map[node].filter(|&to| new.edges.iter().any(|edge| edge.to == new.nodes[to].id)).map(Trigger::LegacyTarget),
        }).collect();
        for edge in seed { self.trigger(scope, edge); }
    }
}

fn edge_key(edge: &Edge) -> (&str, &str, &str) { (&edge.from, &edge.on, &edge.to) }

fn keep_graph(loaded: &mut Loaded, previous: &Loaded, name: &str) {
    if loaded.graphs.contains_key(name) { return }
    let graph = previous.graph(name);
    for node in &graph.nodes {
        if let NodeKind::Graph { graph, .. } = &node.kind { keep_graph(loaded, previous, graph); }
    }
    loaded.graphs.insert(name.into(), graph.clone());
}
