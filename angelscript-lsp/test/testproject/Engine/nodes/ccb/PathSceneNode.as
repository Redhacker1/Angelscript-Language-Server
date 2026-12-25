using namespace IrrAPI::Rendering;
using namespace IrrAPI::SceneSystem;

// Cast an ISceneNode handle to IPathSceneNode for script-side access.
shared interface IPathSceneNode
{
    int getPathNodeCount() const;
    vector3df getPathNodePosition(int idx);
    void setPathNodePosition(int idx, vector3df pos);
    void insertPathNode(int idxBefore, vector3df pos);
    void deletePathNode(int idx);
    vector3df getPointOnPath(float posOnPath, bool relative = false);
    bool isClosedCircle() const;
    void setPathDebugDraw(bool enabled);
}

class PathSceneNode : SceneNode, ISerializable, IScriptAttributeSerializable, IScriptCloneable, IPathSceneNode
{
    PathSceneNode(ISceneNode@ parent = null, int id = -1)
    {
        super(parent, id, vector3df(0, 0, 0), vector3df(0, 0, 0), vector3df(1, 1, 1));
        internal_SetScriptNodeType(cast<ISceneNode@>(this), int(NodeType::Path));
        Nodes.insertLast(vector3df(0, 0, 0));
        Nodes.insertLast(vector3df(10, 5, 5));
        Nodes.insertLast(vector3df(20, 0, 0));
        recalculateBoundingBox();
    }

    int getPathNodeCount() const
    {
        return int(Nodes.length());
    }

    vector3df getPathNodePosition(int idx)
    {
        if (idx < 0 || idx >= int(Nodes.length()))
            return vector3df(0, 0, 0);
        return transformPoint(getAbsoluteTransformation(), Nodes[idx]);
    }

    void setPathNodePosition(int idx, vector3df pos)
    {
        if (idx < 0 || idx >= int(Nodes.length()))
            return;
        matrix4 inverse = getAbsoluteTransformation();
        if (!inverse.makeInverse())
            return;
        Nodes[idx] = transformPoint(inverse, pos);
        recalculateBoundingBox();
    }

    void insertPathNode(int idxBefore, vector3df pos)
    {
        if (idxBefore < 0 || idxBefore > int(Nodes.length()))
            return;
        matrix4 inverse = getAbsoluteTransformation();
        if (!inverse.makeInverse())
            return;
        Nodes.insertAt(idxBefore, transformPoint(inverse, pos));
        recalculateBoundingBox();
    }

    void deletePathNode(int idx)
    {
        if (idx < 0 || idx >= int(Nodes.length()))
            return;
        Nodes.removeAt(idx);
        recalculateBoundingBox();
    }

    vector3df getPointOnPath(float posOnPath, bool relative = false)
    {
        int count = int(Nodes.length());
        if (count < 2)
            return vector3df(0, 0, 0);

        if (IsClosedCircle)
            posOnPath = (posOnPath - floor(posOnPath)) * float(count);
        else
        {
            if (posOnPath < 0.0f) posOnPath = 0.0f;
            if (posOnPath > 1.0f) posOnPath = 1.0f;
            posOnPath *= float(count - 1);
        }

        float base = floor(posOnPath);
        float u = posOnPath - base;
        int idx = int(base) % count;
        vector3df p0 = Nodes[pathIndex(idx - 1, count)];
        vector3df p1 = Nodes[pathIndex(idx, count)];
        vector3df p2 = Nodes[pathIndex(idx + 1, count)];
        vector3df p3 = Nodes[pathIndex(idx + 2, count)];

        float h1 = 2.0f * u * u * u - 3.0f * u * u + 1.0f;
        float h2 = -2.0f * u * u * u + 3.0f * u * u;
        float h3 = u * u * u - 2.0f * u * u + u;
        float h4 = u * u * u - u * u;
        vector3df t1 = (p2 - p0) * Tightness;
        vector3df t2 = (p3 - p1) * Tightness;
        vector3df result = p1 * h1 + p2 * h2 + t1 * h3 + t2 * h4;
        return relative ? result : transformPoint(getAbsoluteTransformation(), result);
    }

    bool isClosedCircle() const { return IsClosedCircle; }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteBox(BoundingBox);
        serializer.WriteF32(Tightness);
        serializer.WriteBool(IsClosedCircle);
        serializer.WriteS32(0);
        serializer.WriteS32(int(Nodes.length()));
        for (uint i = 0; i < Nodes.length(); ++i)
            serializer.Write3DVectF(Nodes[i]);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        BoundingBox = deserializer.ReadBox();
        Tightness = deserializer.ReadF32();
        IsClosedCircle = deserializer.ReadBool();
        deserializer.ReadS32();
        int count = deserializer.ReadS32();
        Nodes.resize(0);
        for (int i = 0; i < count; ++i)
            Nodes.insertLast(deserializer.Read3DVectF());
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        attributes.addBool("IsClosedCircle", IsClosedCircle);
        attributes.addFloat("Tightness", Tightness);
    }

    void deserializeAttributes(IAttributes@ attributes)
    {
        IsClosedCircle = attributes.getAttributeAsBool("IsClosedCircle");
        attributes.getAttributeAsFloat("Tightness", Tightness);
    }

    INativeBridge@ createClone()
    {
        PathSceneNode@ copy = PathSceneNode();
        copy.Nodes = Nodes;
        copy.Tightness = Tightness;
        copy.IsClosedCircle = IsClosedCircle;
        copy.BoundingBox = BoundingBox;
        copy.DebugDraw = DebugDraw;
        return copy;
    }

    void setPathDebugDraw(bool enabled) { DebugDraw = enabled; }

    void onRegisterSceneNode()
    {
        if (!DebugDraw && !internal_IsScriptNodeDebugVisible(cast<ISceneNode@>(this)))
            return;
        SceneManager@ manager = cast<ISceneNode@>(this).getSceneManager();
        if (manager !is null)
            manager.registerNodeForRendering(cast<ISceneNode@>(this), ESceneNodeRenderPass::Auto);
    }

    void render()
    {
        VideoDriver@ driver = GetVideoDriver();
        SceneManager@ manager = cast<ISceneNode@>(this).getSceneManager();
        if (driver is null || manager is null || !manager.hasActiveCamera())
            return;
        bool shadows = driver.isShadowMapEnabled();
        if (shadows) driver.enableShadowMap(false);
        matrix4 identity;
        identity.makeIdentity();
        driver.setTransform(ETransformationState::World, identity);
        Material material;
        material.Lighting = false;
        driver.setMaterial(material);
        SColor color(0, 129, 255, 33);

        if (Nodes.length() == 0)
        {
            vector3df pos = getAbsolutePosition();
            driver.draw3DBox(aabb3df(pos - vector3df(1, 1, 1), pos + vector3df(1, 1, 1)), color);
        }
        else
        {
            for (uint i = 0; i < Nodes.length(); ++i)
            {
                vector3df pos = getPathNodePosition(int(i));
                driver.draw3DBox(aabb3df(pos - vector3df(1, 1, 1), pos + vector3df(1, 1, 1)), color);
                if (i == 0) continue;
                float from = float(i - 1) / float(Nodes.length() - 1);
                float to = float(i) / float(Nodes.length() - 1);
                float delta = (to - from) / 6.0f;
                for (int n = 0; n < 6; ++n)
                {
                    driver.draw3DLine(getPointOnPath(from), getPointOnPath(from + delta), color);
                    from += delta;
                }
            }
        }
        if (shadows) driver.enableShadowMap(true);
    }

    private vector3df transformPoint(const matrix4 &in m, const vector3df &in v) const
    {
        return vector3df(v.X * m.getElement(0, 0) + v.Y * m.getElement(1, 0) + v.Z * m.getElement(2, 0) + m.getElement(3, 0),
                         v.X * m.getElement(0, 1) + v.Y * m.getElement(1, 1) + v.Z * m.getElement(2, 1) + m.getElement(3, 1),
                         v.X * m.getElement(0, 2) + v.Y * m.getElement(1, 2) + v.Z * m.getElement(2, 2) + m.getElement(3, 2));
    }

    private int pathIndex(int idx, int count) const
    {
        if (IsClosedCircle)
        {
            idx %= count;
            return idx < 0 ? idx + count : idx;
        }
        return idx < 0 ? 0 : (idx >= count ? count - 1 : idx);
    }

    private void recalculateBoundingBox()
    {
        aabb3df box;
        if (Nodes.length() > 0)
        {
            box.reset(Nodes[0]);
            for (uint i = 1; i < Nodes.length(); ++i)
                box.addInternalPoint(Nodes[i]);
        }
        BoundingBox = box;
    }

    private array<vector3df> Nodes;
    private float Tightness = 0.5f;
    private bool IsClosedCircle = false;
    private bool DebugDraw = false;
}