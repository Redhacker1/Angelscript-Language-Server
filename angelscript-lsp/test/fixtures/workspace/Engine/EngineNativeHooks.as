ISceneNode@ CreateSceneNode()
{
    return null;
}

int LightID = 1751608422;

using namespace irrlicht::Nodes;
using namespace IrrAPI::Time;

ISceneNode@ DeserializeSceneNode(NativeNodeInformation &in nodeInfo, FlaceDeserializer@ deserializer)
{
    ISceneNode@ outNode = null;
    if (nodeInfo.Type == LightID)
    {
        print("Deserializing light node");
        @outNode = LightSceneNode(nodeInfo, deserializer);
    }
    else if (nodeInfo.Type == int(NodeType::Path))
    {
        PathSceneNode@ path = PathSceneNode(nodeInfo.Parent, nodeInfo.ID);
        path.setPosition(nodeInfo.Position);
        @outNode = path;
    }

    if (@outNode != null && @nodeInfo.Parent != null)
    {
        outNode.setVisible(nodeInfo.Visible);
        outNode.setParent(nodeInfo.Parent);
    }
    return outNode;
}

const int EFAT_ROTATION = 100;
const int EFAT_FLY_STRAIGHT = 101;
const int EFAT_FLY_CIRCLE = 102;

shared IAnimator@ createFlaceAnimator(const int type, IrrAPI::SceneSystem::SceneManager@ newManager)
{
    print("Creating flace animator of type: " + toString(type));
    IAnimator@ animator = null;
    if (type == EFAT_ROTATION)
        @animator = AnimatorRotation(getVirtualTimeMS(), vector3df(0.3f, 0, 0));
    else if (type == EFAT_FLY_STRAIGHT)
        @animator = AnimatorFlyStraight(vector3df(0, 0, 0), vector3df(100, 100, 100), 10000, true, getVirtualTimeMS(), false, false, true);
    else if (type == EFAT_FLY_CIRCLE)
        @animator = AnimatorFlyCircle(getVirtualTimeMS(), vector3df(0, 0, 0), 10.0f, 0.001f, vector3df(0, 1, 0));
    return animator;
}
