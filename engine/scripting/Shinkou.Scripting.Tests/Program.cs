using Shinkou.Engine.Scripting;

var tests = new ScriptTests();
tests.ComponentLifecycleMatchesNativeWorld();
tests.EcsGenerationAndSystemLifecycleWork();
tests.ObjectStorageAndCommonComponentEntryPointWork();
tests.MultipleComponentsAreOptInAndOrdered(ObjectStorage.Regular);
tests.MultipleComponentsAreOptInAndOrdered(ObjectStorage.Ecs);
tests.UpdateSnapshotTracksMutations();
tests.StableComponentUpdatesReuseSnapshots();
Console.WriteLine("C# scripting tests passed");

sealed class ProbeComponent : ScriptComponent
{
    public static List<string>? Events { get; set; }
    private static List<string> Log => Events ?? throw new InvalidOperationException("Probe event sink is not configured.");
    protected override void OnAttach() => Log.Add("attach");
    protected override void OnCreate() => Log.Add("create");
    protected override void OnEnable() => Log.Add("enable");
    protected override void OnDisable() => Log.Add("disable");
    protected override void OnUpdate(float _) => Log.Add("update");
    protected override void OnDestroyRequested() => Log.Add("destroy-requested");
    protected override void OnDestroy() => Log.Add("destroy");
}

sealed class ProbeSystem : EcsSystem
{
    private readonly List<string> events;
    public ProbeSystem(List<string> values) => events = values;
    public override int Order => 10;
    protected override void OnCreate() => events.Add("system-create");
    protected override void OnEnable() => events.Add("system-enable");
    protected override void OnUpdate(float _) => events.Add("system-update");
    protected override void OnDestroy() => events.Add("system-destroy");
}

public sealed class LoadableComponent : ScriptComponent { }

[AllowMultipleComponents]
public class LayerComponent : ScriptComponent
{
    public int Updates { get; private set; }
    public int Disables { get; private set; }
    public int Destructions { get; private set; }
    public Action? WhenDisabled { get; set; }
    public Action? WhenUpdated { get; set; }
    protected override void OnUpdate(float _)
    {
        ++Updates;
        WhenUpdated?.Invoke();
    }
    protected override void OnDisable()
    {
        ++Disables;
        WhenDisabled?.Invoke();
    }
    protected override void OnDestroy() => ++Destructions;

    // Instance removal must still use identity for scripts with value equality.
    public override bool Equals(object? other) => other is LayerComponent;
    public override int GetHashCode() => 0;
}

sealed class UniqueLayerComponent : LayerComponent { }

sealed class ScriptTests
{
    public void ComponentLifecycleMatchesNativeWorld()
    {
        using var world = new World();
        var events = new List<string>();
        ProbeComponent.Events = events;
        var parent = world.CreateObject("parent");
        var child = parent.CreateChild("child");
        var probe = child.AddComponent<ProbeComponent>();
        Assert.Sequence(events, "attach", "create", "enable");

        world.Update(0.016f);
        Assert.Sequence(events, "attach", "create", "enable", "update");
        parent.SetActive(false);
        Assert.Equal(1, events.Count(value => value == "disable"));
        parent.SetActive(true);
        Assert.Equal(2, events.Count(value => value == "enable"));

        child.Destroy();
        Assert.Equal(1, events.Count(value => value == "destroy-requested"));
        Assert.Equal(1, events.Count(value => value == "destroy"));
        Assert.True(!child.Handle.Valid, "Destroyed child must not remain in the world lookup.");
        Assert.True(probe.LifecycleState == LifecycleState.Destroyed, "Destroyed component must reach Destroyed state.");
    }

    public void EcsGenerationAndSystemLifecycleWork()
    {
        using var world = new World();
        var events = new List<string>();
        var system = new ProbeSystem(events);
        world.AddSystem(system);
        Assert.Sequence(events, "system-create", "system-enable");

        var objectWithEntity = world.CreateObject("ecs");
        var first = objectWithEntity.EnableEcs();
        objectWithEntity.AddEcsComponent(new Position(3));
        Assert.Equal(1, world.Ecs.Query<Position>().Count());
        objectWithEntity.DisableEcs();
        var second = objectWithEntity.EnableEcs();
        Assert.True(first.Id == second.Id && first.Generation != second.Generation, "ECS IDs must use generations.");
        Assert.True(!world.Ecs.Valid(first) && world.Ecs.Valid(second), "Stale ECS handles must be rejected.");

        world.Update(0.016f);
        Assert.Equal(1, events.Count(value => value == "system-update"));
        world.ClearSystems();
        Assert.Equal(1, events.Count(value => value == "system-destroy"));

        using var assembly = ScriptAssembly.Load(typeof(LoadableComponent).Assembly.Location);
        using var mountedWorld = new World();
        mountedWorld.MountScriptAssembly(assembly);
        var loadedObject = mountedWorld.CreateObject("loaded");
        var loaded = loadedObject.AddComponent(typeof(LoadableComponent).FullName!);
        Assert.True(loaded?.GetType().FullName == typeof(LoadableComponent).FullName,
            "Compiled assemblies must expose constructible script components.");
        var multiName = typeof(LayerComponent).FullName!;
        var mountedFirst = loadedObject.AddComponent(multiName);
        var mountedSecond = loadedObject.AddComponent(multiName);
        Assert.True(mountedFirst != null && mountedSecond != null && !ReferenceEquals(mountedFirst, mountedSecond),
            "Loaded script types must respect their own multiplicity attribute.");
    }

    public void ObjectStorageAndCommonComponentEntryPointWork()
    {
        using var world = new World();
        var events = new List<string>();
        ProbeComponent.Events = events;
        var ecsObject = world.CreateObject("ecs", storage: ObjectStorage.Ecs);
        var component = ecsObject.AddEcsComponent(new ProbeComponent());
        Assert.True(ecsObject.Storage == ObjectStorage.Ecs && ecsObject.HasEcsEntity,
            "ECS storage must be selected at object creation.");
        Assert.True(ReferenceEquals(component, ecsObject.GetEcsComponent<ProbeComponent>()),
            "Script components must use the same object component through the ECS entry point.");
        world.Update(0.016f);
        Assert.Equal(1, events.Count(value => value == "update"));
        ecsObject.Destroy();
        Assert.Equal(1, events.Count(value => value == "destroy"));
    }

    public void MultipleComponentsAreOptInAndOrdered(ObjectStorage storage)
    {
        using var world = new World();
        world.RegisterComponent<LayerComponent>("Layer");
        var root = world.CreateObject("root");
        var owner = root.CreateChild("owner", storage);
        var transform = owner.Transform;
        Assert.Rejected(() => owner.AddComponent("Transform"));
        Assert.Rejected(() => owner.AddEcsComponent<TransformComponent>());
        Assert.True(!owner.RemoveComponent(transform) && !owner.RemoveComponent<TransformComponent>() &&
                    !owner.RemoveEcsComponent<TransformComponent>() && ReferenceEquals(transform, owner.Transform),
            "The required Transform must survive all removal paths.");

        owner.AddComponent<UniqueLayerComponent>();
        Assert.Rejected(() => owner.AddComponent<UniqueLayerComponent>());
        Assert.Rejected(() => owner.AddEcsComponent(new UniqueLayerComponent()));
        Assert.Equal(0, owner.GetComponents<LayerComponent>().Length);
        var first = owner.AddComponent<LayerComponent>();
        var middle = owner.AddEcsComponent(new LayerComponent { Enabled = false });
        var last = (LayerComponent)owner.AddComponent("Layer")!;
        Assert.Rejected(() => owner.AddComponent(middle));
        Assert.True(!root.RemoveComponent(middle), "Another owner must not remove this instance.");
        Assert.True(ReferenceEquals(owner.GetEcsComponent<LayerComponent>(), first),
            "Legacy single lookups must use the first attached instance.");
        var snapshot = owner.GetEcsComponents<LayerComponent>();
        Assert.Equal(3, snapshot.Length);
        Assert.True(ReferenceEquals(first, snapshot[0]) && ReferenceEquals(middle, snapshot[1]) &&
                    ReferenceEquals(last, snapshot[2]), "Disabled instances must retain their position.");
        world.Update(0.016f);
        Assert.Equal(1, first.Updates);
        Assert.Equal(0, middle.Updates);
        Assert.Equal(1, last.Updates);
        Assert.True(owner.RemoveEcsComponent(middle) && !owner.RemoveComponent(middle),
            "Instance removal must be exact and idempotent.");
        Assert.Equal(1, middle.Destructions);
        Assert.Equal(0, middle.Disables);
        Assert.Rejected(() => owner.AddComponent(middle));
        var buffer = new List<LayerComponent>(snapshot);
        owner.GetComponents(buffer);
        Assert.Equal(2, buffer.Count);
        Assert.True(ReferenceEquals(first, buffer[0]) && ReferenceEquals(last, buffer[1]),
            "Removal must preserve the order of surviving instances.");
        Assert.True(owner.RemoveComponent<LayerComponent>() && ReferenceEquals(owner.GetComponent<LayerComponent>(), last),
            "Type removal must promote the next instance.");
        Assert.Equal(1, first.Disables);
        Assert.Equal(1, first.Destructions);
        var other = owner.AddComponent<LayerComponent>();
        last.WhenDisabled = () => owner.RemoveComponent(other);
        root.SetActive(false);
        Assert.True(!last.IsActiveAndEnabled && other.Destructions == 1 && other.Disables == 1,
            "Disabling an owner must permit removing a sibling during a callback.");
        root.SetActive(true);
        Assert.True(last.IsActiveAndEnabled && owner.RemoveEcsComponent<LayerComponent>(),
            "The surviving instance must remain available through the ECS entry point.");
        Assert.Equal(1, last.Destructions);
        owner.GetEcsComponents(buffer);
        Assert.Equal(0, buffer.Count);
        Assert.Equal(3, snapshot.Length);
        Assert.Equal(1, owner.GetComponents<UniqueLayerComponent>().Length);
    }

    public void UpdateSnapshotTracksMutations()
    {
        using var world = new World();
        var owner = world.CreateObject("callback edits", storage: ObjectStorage.Ecs);
        var first = owner.AddComponent<LayerComponent>();
        var removed = owner.AddComponent<LayerComponent>();
        var retained = owner.AddComponent<LayerComponent>();
        var added = new LayerComponent();
        first.WhenUpdated = () =>
        {
            first.WhenUpdated = null;
            Assert.True(owner.RemoveComponent(removed), "A callback must be able to remove a sibling.");
            owner.AddEcsComponent(added);
        };
        world.Update(0.016f);
        Assert.Equal(0, removed.Updates);
        Assert.Equal(1, removed.Disables);
        Assert.Equal(1, removed.Destructions);
        Assert.Equal(0, added.Updates);
        Assert.Equal(1, retained.Updates);
        world.Update(0.016f);
        Assert.Equal(1, added.Updates);
        Assert.Equal(2, retained.Updates);
        retained.WhenUpdated = owner.Destroy;
        world.Update(0.016f);
        Assert.Equal(1, added.Updates);
        Assert.Equal(1, added.Disables);
        Assert.Equal(1, added.Destructions);
        Assert.Equal(1, removed.Disables);
        Assert.Equal(0, owner.GetComponents<LayerComponent>().Length);
    }

    public void StableComponentUpdatesReuseSnapshots()
    {
        static long Measure(World world)
        {
            for (var i = 0; i < 32; ++i)
                world.Update(0.016f);
            var before = GC.GetAllocatedBytesForCurrentThread();
            for (var i = 0; i < 128; ++i)
                world.Update(0.016f);
            return GC.GetAllocatedBytesForCurrentThread() - before;
        }

        using var world = new World();
        var owner = world.CreateObject("steady state");
        for (var i = 0; i < 32; ++i)
            owner.AddComponent<LayerComponent>();
        // Account for world-level allocations using the same inactive root.
        owner.SetActive(false);
        var baseline = Measure(world);
        owner.SetActive(true);
        var active = Measure(world);
        Assert.True(active <= baseline + 1024,
            $"Steady updates allocated {active} bytes vs. {baseline} for an inactive object.");
    }

    private sealed record Position(int Value);
}

static class Assert
{
    public static void Rejected(Action action)
    {
        try { action(); }
        catch (InvalidOperationException) { return; }
        throw new InvalidOperationException("Expected operation to be rejected.");
    }

    public static void True(bool condition, string message)
    {
        if (!condition) throw new InvalidOperationException(message);
    }

    public static void Equal<T>(T expected, T actual)
    {
        if (!EqualityComparer<T>.Default.Equals(expected, actual))
            throw new InvalidOperationException($"Expected {expected}, got {actual}.");
    }

    public static void Sequence(IReadOnlyList<string> actual, params string[] expected)
    {
        Equal(expected.Length, actual.Count);
        for (var index = 0; index < expected.Length; ++index)
            Equal(expected[index], actual[index]);
    }
}
